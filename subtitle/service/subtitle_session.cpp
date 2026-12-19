#include "subtitle/service/subtitle_session.h"

#include "subtitle/core/diagnostic_log.h"
#include "subtitle/live/local_agreement.h"
#include "subtitle/live/sentence_fixer.h"
#include "subtitle/live/subtitle_merger.h"
#include "subtitle/tap/audio_tap.h"

#include <QDateTime>
#include <QDebug>
#include <QTimer>

#include <algorithm>
#include <atomic>
#include <optional>
#include <thread>
#include <utility>

using namespace subtitle;

struct SubtitleSession::Impl final : IAsrResultSink {
    enum class State { Live, Finishing, Done, Failed };

    Impl(SubtitleSession *owner, JobId job, SubtitleSessionDeps dependencies)
        : session(owner), id(job), deps(std::move(dependencies)), timer(owner)
    {
        if (!deps.clock) deps.clock = &clock;
        if (!deps.timeline) deps.timeline = std::make_unique<PauseTimelineMapper>();
        QObject::connect(&timer, &QTimer::timeout, owner, [this] { tick(); });
    }

    ~Impl() override
    {
        cancelled = true;
        timer.stop();
        if (worker && !joined) {
            worker->requestStop();
            worker->join(std::chrono::seconds(3));
        }
        worker.reset();
        if (offline.joinable()) offline.join();
        if (archiveOpen) deps.archive->finish(false);
    }

    SubtitleSession *session;
    JobId id;
    SteadyClock clock;
    SubtitleSessionDeps deps;
    QTimer timer;
    std::shared_ptr<AudioTap> tap;
    std::unique_ptr<LiveAsrWorker> worker;
    SubtitleDocument doc;
    SentenceFixer fixer{FixerRules{}};
    LocalAgreement agreement{2, 300};
    std::unique_ptr<SubtitleMerger> merger;
    FinalizeContext context;
    ServiceDiagnostics metrics;
    State state = State::Live;
    std::string modelId;
    SegId nextSegment = 0;
    int64_t lastBoundary = -1, lastResultEnd = 0;
    QString confirmed, tentative;
    int partIntervalMs = 0;
    std::optional<int64_t> lastPartMs, droppedAtFed;
    bool dirty = false, streaming = false, archiveOpen = false;
    bool ended = false, eof = false, joined = false, stopped = false;
    std::atomic<bool> cancelled{false};
    std::thread offline;

    template<class Callback>
    void post(Callback callback)
    {
        QMetaObject::invokeMethod(session, std::move(callback), Qt::QueuedConnection);
    }

    void report(bool justDropped = false)
    {
        const auto stats = worker ? worker->stats() : LiveAsrStats{};
        metrics.sampledUtcMs = QDateTime::currentMSecsSinceEpoch();
        if (stats.fed16k > metrics.fed16k) metrics.lastProgressUtcMs = metrics.sampledUtcMs;
        metrics.received16k = stats.received16k;
        metrics.fed16k = stats.fed16k;
        metrics.splices = stats.splices;
        metrics.lagSec = stats.lagSec;
        metrics.rtfEwma = stats.rtfEwma;
        metrics.lagDropEvents = stats.lagDropEvents;
        metrics.lagDroppedSamples16k = stats.lagDroppedSamples16k;
        metrics.tapEmergencyDrops = stats.tapEmergencyDrops;
        metrics.backlogSamples48k = tap ? tap->backlogSamples() : 0;
        if (!justDropped && droppedAtFed && stats.fed16k > *droppedAtFed) droppedAtFed.reset();
        const auto name = state == State::Failed ? "failed" : state == State::Done ? "done" :
                          state == State::Finishing ? "finishing" : droppedAtFed ? "lagging" : "live";
        emit session->stateChanged(id, name, stats.lagSec);
    }

    void display(bool clear = false)
    {
        const bool show = !clear && state == State::Live && lastResultEnd > lastBoundary;
        const auto prefix = show ? merger->current() : std::nullopt;
        const auto solid = prefix ? QString::fromStdString(prefix->confirmedText) : QString{};
        const auto draft = prefix ? QString::fromStdString(prefix->tentativeText) : QString{};
        if (solid == confirmed && draft == tentative) return;
        confirmed = solid;
        tentative = draft;
        emit session->currentSplitChanged(id, confirmed, tentative);
    }

    void fail(Status status)
    {
        if (state == State::Failed || state == State::Done) return;
        state = State::Failed;
        display(true);
        report();
        emit session->failed(id, int(status.code), QString::fromStdString(status.message));
    }

    void flushPart()
    {
        if (!dirty || state == State::Failed) return;
        const auto now = deps.clock->nowMs();
        if (lastPartMs && now - *lastPartMs < partIntervalMs) return;
        const auto status = merger->flushPart(srtPartPath(context.srt), {});
        if (!status.ok()) { fail(status); return; }
        lastPartMs = now;
        dirty = false;
    }

    void onResults(std::vector<AsrResult> results) override
    {
        post([this, results = std::move(results)]() mutable {
            if (state == State::Failed) return;
            for (auto &result : results) {
                if (result.kind == AsrResultKind::Stream) {
                    if (!streaming || state != State::Live) continue;
                    lastResultEnd = std::max(lastResultEnd, result.end16k);
                    merger->onStream({id, result.utt, result.begin16k, result.end16k, std::move(result.text),
                                      std::move(result.words), result.endpoint, result.decodeMs, {}});
                    ++metrics.streamN;
                    metrics.streamRevisions = merger->streamRevisions();
                    const auto lag = double(worker->stats().received16k - result.end16k) / kAsrSampleRate;
                    metrics.streamLagMaxSec = std::max(metrics.streamLagMaxSec, lag);
                    continue;
                }
                const auto revision = doc.revision();
                lastResultEnd = std::max(lastResultEnd, result.end16k);
                merger->onFinal({id, nextSegment++, result.begin16k, result.end16k, std::move(result.text),
                                 std::move(result.language), std::move(result.emotion), std::move(result.event),
                                 std::move(result.words), result.forcedCut, result.decodeMs, 1, modelId});
                dirty |= doc.revision() != revision;
            }
            display();
            flushPart();
        });
    }

    void onBoundary(int64_t at16k) override
    {
        post([this, at16k] {
            lastBoundary = at16k;
            merger->onSplice(at16k);
            display(true);
        });
    }

    void onDropped(DroppedRange range) override
    {
        post([this, range] {
            context.dropped.push_back(range);
            const auto line = "[SubDiag:obs] job=" + std::to_string(id) + " dropped begin16k=" +
                std::to_string(range.begin16k) + " end16k=" + std::to_string(range.end16k) +
                " archived=" + (range.archived ? "1" : "0");
            diagnostic::log(line.c_str());
            droppedAtFed = metrics.fed16k;
            if (state == State::Live) report(true);
        });
    }

    void onFailed(Status status) override
    {
        post([this, status = std::move(status)] { fail(status); });
    }

    void onFinished(int64_t total16k) override
    {
        post([this, total16k, boundaries = deps.timeline->boundaries16k()]() mutable {
            context.total16k = total16k;
            context.boundaries16k = std::move(boundaries);
            eof = true;
        });
    }

    Status writeSidecar()
    {
        auto path = context.srt;
        path.replace_extension(".subrec.json");
        return writeFileAtomic(path, "{\"incomplete\":false,\"segments\":" + toJson(doc.segmentsForSidecar()) + "}");
    }

    void done()
    {
        stopped = true;
        state = State::Done;
        report();
        emit session->finished(id, QString::fromStdString(context.srt.u8string()));
    }

    void refine()
    {
        Status status;
        try {
            status = deps.finalizer->run(context, doc, cancelled);
        } catch (...) {
            status = Status::error(ErrorCode::InternalError);
        }
        post([this, status] {
            offline.join();
            if (cancelled) { stopped = true; return; }
            if (status.ok()) {
                auto saved = merger->finalizeRefined(context.srt, {}, false);
                if (saved.ok()) saved = writeSidecar();
                if (!saved.ok()) { fail(saved); stopped = true; return; }
            } else {
                qWarning() << "[SubDiag:obs] keeping live SRT, finalizer code=" << int(status.code);
            }
            done();
        });
    }

    void complete()
    {
        timer.stop();
        if (archiveOpen) {
            const bool keep = context.mp4Finalized && !cancelled && deps.archive->enabled() && deps.archive->lastError().ok();
            const auto status = deps.archive->finish(keep);
            archiveOpen = false;
            if (keep && status.ok() && deps.archive->lastError().ok()) context.archiveWav = deps.archive->path();
        }
        if (state == State::Failed) { stopped = true; return; }
        if (!context.mp4Finalized) {
            const auto status = merger->flushPart(srtPartPath(context.srt), {});
            fail(status.ok() ? Status::error(ErrorCode::JobCancelled) : status);
            stopped = true;
            return;
        }
        auto status = merger->finalize(context.srt, {});
        if (status.ok()) status = writeSidecar();
        if (!status.ok()) { fail(status); stopped = true; return; }
        std::error_code error;
        std::filesystem::remove(srtPartPath(context.srt), error);
        try {
            if (deps.finalizer && deps.finalizer->accepts(context)) {
                offline = std::thread([this] { refine(); });
                return;
            }
        } catch (...) {
            qWarning() << "[SubDiag:obs] keeping live SRT, finalizer could not start";
        }
        done();
    }

    void tick()
    {
        if (!joined && worker->join(std::chrono::milliseconds(0))) {
            timer.stop();
            post([this] {
                joined = true;
                if (!eof) {
                    ended = true;
                    fail(Status::error(ErrorCode::JobCancelled));
                }
                if (ended) complete();
                else timer.start();
            });
            return;
        }
        if (joined && ended) { complete(); return; }
        if (state == State::Failed) return;
        display();
        flushPart();
        report();
    }
};

SubtitleSession::SubtitleSession(JobId id, SubtitleSessionDeps deps, QObject *parent)
    : QObject(parent), m_impl(std::make_unique<Impl>(this, id, std::move(deps))) {}

SubtitleSession::~SubtitleSession() = default;

ServiceDiagnostics SubtitleSession::diagnostics() const { return m_impl->metrics; }
bool SubtitleSession::isStopped() const { return m_impl->stopped; }

void SubtitleSession::start(QString mp4, std::shared_ptr<AudioTap> tap, EngineRequest request,
                            CueConfig cue, LiveConfig live)
{
    auto &impl = *m_impl;
    if (impl.worker || impl.stopped) return;
    impl.tap = std::move(tap);
    impl.context.mp4 = std::filesystem::u8path(mp4.toStdString());
    impl.context.srt = srtPathForMp4(impl.context.mp4);
    impl.modelId = request.modelId;
    impl.streaming = request.stream.has_value();
    impl.partIntervalMs = std::max(0, live.partFlushIntervalMs);
    impl.merger = std::make_unique<SubtitleMerger>(impl.doc, cue, impl.fixer, impl.agreement, *impl.deps.clock);
    impl.merger->setLiveConfig(live);
    auto &deps = impl.deps;
    if (deps.archive) impl.archiveOpen = deps.archive->begin(impl.context.mp4).ok();
    request.vad.maxSegmentMs = live.maxSegmentMs;
    LiveAsrWorker::Deps inputs{impl.tap, deps.backend.get(), impl.archiveOpen ? deps.archive.get() : nullptr,
                               deps.timeline.get(), &impl, deps.clock, deps.lag, std::move(request)};
    impl.worker = std::make_unique<LiveAsrWorker>(std::move(inputs));
    const auto status = impl.worker->start();
    if (!status.ok()) {
        if (impl.tap) impl.tap->abort();
        impl.fail(status);
        impl.complete();
        return;
    }
    impl.timer.start(100);
    impl.report();
}

void SubtitleSession::endRecording(bool mp4Finalized)
{
    auto &impl = *m_impl;
    if (!impl.worker || impl.ended || impl.stopped) return;
    impl.ended = true;
    impl.context.mp4Finalized = mp4Finalized;
    impl.tap->finish();
    if (impl.state == Impl::State::Failed) return;
    impl.state = Impl::State::Finishing;
    impl.display(true);
    impl.report();
}

void SubtitleSession::cancel()
{
    auto &impl = *m_impl;
    if (impl.stopped || impl.cancelled.exchange(true)) return;
    impl.ended = true;
    if (impl.tap) impl.tap->abort();
    if (impl.worker) impl.worker->requestStop();
    else impl.stopped = true;
    impl.fail(Status::error(ErrorCode::JobCancelled));
}
