#include "subtitle/service/subtitle_session.h"

#include "subtitle/core/diagnostic_log.h"
#include "subtitle/live/local_agreement.h"
#include "subtitle/live/sentence_fixer.h"
#include "subtitle/live/subtitle_merger.h"
#include "subtitle/tap/audio_tap.h"
#include "subtitle/text/glossary_stage.h"
#include "subtitle/text/text_pipeline.h"

#include <QDateTime>
#include <QDebug>
#include <QTimer>

#include <algorithm>
#include <atomic>
#include <deque>
#include <optional>
#include <thread>
#include <utility>

using namespace subtitle;

struct SubtitleSession::Impl final : IAsrResultSink {
    enum class State { Live, Finishing, Done, Failed };

    Impl(SubtitleSession *owner, JobId job, SubtitleSessionDeps dependencies)
        : session(owner), id(job), deps(std::move(dependencies)), timer(owner),
          glossary(text.add(std::make_unique<GlossaryStage>(std::move(deps.glossary))))
    {
        // Further text features go here, in the order they should run: text.add(...).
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
            // 3 s is a diagnostic threshold, not an exit bound: destruction waits for the in-process call.
            if (!worker->join(std::chrono::seconds(3))) {
                qWarning() << "[SubDiag:obs] job=" << id << "join timed out after 3s; exit waits for the backend call";
                while (!worker->join(std::chrono::minutes(1))) {}
            }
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
    TextPipeline text;
    GlossaryStage &glossary;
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
    int partIntervalMs = 0, ticksSinceReport = 0;
    double tickStreamLag = 0; // oldest draft since the last diagnostic tick, seconds behind the audio
    std::optional<int64_t> lastPartMs, lastLagDropMs;
    struct PendingDrop {
        DroppedRange range;
        uint64_t gapSamplesBefore = 0;
        bool boundarySeen = false;
    };
    std::deque<PendingDrop> pendingWorkerDrops;
    std::optional<int64_t> lastPtsGapEnd16k;
    uint64_t classifiedGapSamples = 0;
    bool dirty = false, streaming = false, archiveOpen = false;
    bool ended = false, eof = false, joined = false, stopped = false;
    bool shuttingDown = false, srtSaved = false;
    std::atomic<bool> cancelled{false};
    std::thread offline;
    int64_t lastObsTickUtcMs = -1;

    const char *stateName() const
    {
        return state == State::Failed ? "failed" : state == State::Done ? "done" :
               state == State::Finishing ? "finishing" : lastLagDropMs ? "lagging" : "live";
    }

    template<class Callback>
    void post(Callback callback)
    {
        QMetaObject::invokeMethod(session, std::move(callback), Qt::QueuedConnection);
    }

    void logObsTick(int64_t utcMs)
    {
        const auto tapStats = tap ? tap->stats() : AudioTap::Stats{};
        const auto name = stateName();
        qInfo() << "[SubDiag:obs] tick"
                << "utcMs=" << utcMs
                << "job=" << id
                << "state=" << name
                << "lagSec=" << metrics.lagSec
                << "rtfEwma=" << metrics.rtfEwma
                << "received16k=" << metrics.received16k
                << "fed16k=" << metrics.fed16k
                << "backlogSamples48k=" << metrics.backlogSamples48k
                << "splices=" << metrics.splices
                << "lagDropEvents=" << metrics.lagDropEvents
                << "lagDroppedSamples16k=" << metrics.lagDroppedSamples16k
                << "tapEmergencyDrops=" << metrics.tapEmergencyDrops
                << "tapMaxPushNs=" << tapStats.maxPushNs
                << "tapDroppedBlocks=" << tapStats.droppedBlocks
                << "tapPushed=" << tapStats.pushed
                << "streamN=" << metrics.streamN
                << "streamLagSec=" << tickStreamLag;
        tickStreamLag = 0;
        lastObsTickUtcMs = utcMs;
    }

    void report(bool forceObsTick = false)
    {
        ticksSinceReport = 0;
        const auto stats = worker ? worker->stats() : LiveAsrStats{};
        metrics.sampledUtcMs = QDateTime::currentMSecsSinceEpoch();
        if (stats.fed16k > metrics.fed16k) metrics.lastProgressUtcMs = metrics.sampledUtcMs;
        metrics.received16k = stats.received16k;
        metrics.fed16k = stats.fed16k;
        metrics.splices = stats.splices;
        metrics.lagSec = stats.lagSec;
        metrics.rtfEwma = stats.rtfEwma;
        metrics.tapEmergencyDrops = stats.tapEmergencyDrops;
        metrics.backlogSamples48k = tap ? tap->backlogSamples() : 0;
        if (lastLagDropMs && deps.clock->nowMs() - *lastLagDropMs >= 3000 && stats.lagSec < deps.lag.keepMs / 1000.0)
            lastLagDropMs.reset();
        const auto name = stateName();
        emit session->stateChanged(id, name, stats.lagSec);
        if (forceObsTick || lastObsTickUtcMs < 0 || metrics.sampledUtcMs - lastObsTickUtcMs >= 1000)
            logObsTick(metrics.sampledUtcMs);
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
        if (merger && !srtSaved) {
            const auto saved = merger->flushPart(srtPartPath(context.srt), {});
            if (!saved.ok()) qWarning() << "[SubDiag:obs] job=" << id << "recovery part write failed code=" << int(saved.code);
        }
        state = State::Failed;
        display(true);
        report(true);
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
            if (stopped || state == State::Failed || state == State::Done) return;
            for (auto &result : results) {
                text.run(result);
                if (result.kind == AsrResultKind::Stream) {
                    if (!streaming || state != State::Live) continue;
                    lastResultEnd = std::max(lastResultEnd, result.end16k);
                    merger->onStream({id, result.utt, result.begin16k, result.end16k, std::move(result.text),
                                      std::move(result.words), result.endpoint, result.decodeMs, {}});
                    ++metrics.streamN;
                    metrics.streamRevisions = merger->streamRevisions();
                    const auto lag = double(worker->stats().received16k - result.end16k) / kAsrSampleRate;
                    metrics.streamLagMaxSec = std::max(metrics.streamLagMaxSec, lag);
                    tickStreamLag = std::max(tickStreamLag, lag);
                    continue;
                }
                const auto revision = doc.revision();
                const auto segmentId = nextSegment++;
                lastResultEnd = std::max(lastResultEnd, result.end16k);
                const bool shown = state == State::Live && result.end16k > lastBoundary;
                qInfo().noquote() << QStringLiteral("[SubDiag:obs] final job=%1 id=%2 begin16k=%3 end16k=%4 forced=%5 decodeMs=%6 utcMs=%7 state=%8 shown=%9")
                    .arg(QString::number(static_cast<qulonglong>(id)))
                    .arg(QString::number(static_cast<qulonglong>(segmentId)))
                    .arg(QString::number(result.begin16k))
                    .arg(QString::number(result.end16k))
                    .arg(result.forcedCut ? QStringLiteral("1") : QStringLiteral("0"))
                    .arg(QString::number(result.decodeMs, 'f', 3))
                    .arg(QString::number(QDateTime::currentMSecsSinceEpoch()))
                    .arg(QString::fromLatin1(stateName()))
                    .arg(shown ? QStringLiteral("1") : QStringLiteral("0"));
                merger->onFinal({id, segmentId, result.begin16k, result.end16k, std::move(result.text),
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
            if (stopped || state == State::Failed || state == State::Done) return;
            for (auto &pending : pendingWorkerDrops) {
                if (!pending.boundarySeen && pending.range.end16k <= at16k) pending.boundarySeen = true;
            }
            lastBoundary = at16k;
            merger->onSplice(at16k);
            display(true);
        });
    }

    void onDropped(DroppedRange range) override
    {
        const auto gapSamplesBefore = worker ? worker->stats().gapSamples : 0;
        post([this, range, gapSamplesBefore] {
            if (stopped || state == State::Failed || state == State::Done) return;
            pendingWorkerDrops.push_back({range, gapSamplesBefore, false});
        });
    }

    void classifyDrops(bool force = false)
    {
        if (stopped || state == State::Failed || state == State::Done) {
            pendingWorkerDrops.clear();
            return;
        }
        const auto currentGapSamples = worker ? worker->stats().gapSamples : classifiedGapSamples;
        while (!pendingWorkerDrops.empty() && (force || pendingWorkerDrops.front().boundarySeen)) {
            const auto pending = pendingWorkerDrops.front();
            pendingWorkerDrops.pop_front();
            const bool ptsGap = !force && pending.range.archived && currentGapSamples > classifiedGapSamples &&
                currentGapSamples > pending.gapSamplesBefore;
            if (ptsGap) classifiedGapSamples = currentGapSamples;
            postDrop(pending.range, ptsGap);
        }
    }

    void postDrop(DroppedRange range, bool ptsGap)
    {
        if (stopped || state == State::Failed || state == State::Done) return;
        const bool archive = archiveOpen && deps.archive->enabled();
        context.dropped.push_back(range);
        const auto rangeSamples = range.end16k - range.begin16k;
        const bool gapTail = range.archived && lastPtsGapEnd16k && range.begin16k == *lastPtsGapEnd16k &&
            rangeSamples < int64_t(deps.lag.feedChunkMs) * kAsrSamplesPerMs;
        const bool hole = ptsGap || gapTail;
        const int64_t lagSamples = hole ? 0 : rangeSamples;
        if (hole) lastPtsGapEnd16k = range.end16k;
        else lastPtsGapEnd16k.reset();
        const bool silence = range.archived && hole;
        const auto line = "[SubDiag:obs] job=" + std::to_string(id) + (silence ? " gap" : " dropped") + " begin16k=" +
            std::to_string(range.begin16k) + " end16k=" + std::to_string(range.end16k) +
            " archived=" + (range.archived ? "1" : "0") + " archive=" + (archive ? "1" : "0");
        diagnostic::log(line.c_str());
        if (silence) return;
        if (range.archived) {
            ++metrics.lagDropEvents;
            metrics.lagDroppedSamples16k += uint64_t(lagSamples);
        }
        const bool alreadyLagging = lastLagDropMs.has_value();
        lastLagDropMs = deps.clock->nowMs();
        if (!alreadyLagging && state == State::Live) report();
    }

    void onFailed(Status status) override
    {
        post([this, status = std::move(status)] { fail(status); });
    }

    void onFinished(int64_t total16k) override
    {
        post([this, total16k, boundaries = deps.timeline->boundaries16k()]() mutable {
            if (stopped || state == State::Failed || state == State::Done) return;
            context.total16k = total16k;
            context.boundaries16k = std::move(boundaries);
            eof = true;
            classifyDrops(true);
        });
    }

    void writeSidecar(bool incomplete)
    {
        auto path = context.srt;
        path.replace_extension(".subrec.json");
        const auto status = writeFileAtomic(path, std::string("{\"incomplete\":") + (incomplete ? "true" : "false") +
            ",\"segments\":" + toJson(doc.segmentsForSidecar()) + "}");
        if (!status.ok()) qWarning() << "[SubDiag:obs] job=" << id << "sidecar write failed code=" << int(status.code);
    }

    Status saveSrt(bool incomplete)
    {
        const auto status = merger->finalize(context.srt, {});
        if (!status.ok()) return status;
        srtSaved = true;
        writeSidecar(incomplete);
        std::error_code error;
        std::filesystem::remove(srtPartPath(context.srt), error);
        return status;
    }

    void done()
    {
        stopped = true;
        state = State::Done;
        report(true);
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
                const auto saved = merger->finalizeRefined(context.srt, {}, false);
                if (!saved.ok()) { fail(saved); stopped = true; return; }
                writeSidecar(false);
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
            fail(Status::error(shuttingDown ? ErrorCode::ShutdownIncomplete : ErrorCode::JobCancelled));
            stopped = true;
            return;
        }
        const auto status = saveSrt(false);
        if (!status.ok()) { fail(status); stopped = true; return; }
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
                if (stopped) return;
                classifyDrops(true);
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
        classifyDrops();
        display();
        flushPart();
        if (++ticksSinceReport >= 3) report();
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
    if (deps.archive) {
        const auto status = deps.archive->begin(impl.context.mp4);
        impl.archiveOpen = status.ok();
        if (!status.ok()) qWarning() << "[SubDiag:obs] job=" << impl.id << "archive begin failed code=" << int(status.code);
    }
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

void SubtitleSession::setGlossary(std::vector<GlossaryEntry> glossary)
{
    m_impl->glossary.setGlossary(std::move(glossary)); // results are handled on this thread too
}

void SubtitleSession::shutdown(bool timedOut)
{
    auto &impl = *m_impl;
    if (impl.stopped || !impl.worker) return;
    if (!impl.ended) {
        impl.shuttingDown = true;
        endRecording(false);
    }
    if (!timedOut || impl.state == Impl::State::Failed) return;
    impl.timer.stop();
    impl.cancelled = true;
    impl.worker->requestStop();
    if (impl.context.mp4Finalized && !impl.srtSaved) {
        const auto status = impl.saveSrt(true);
        if (!status.ok()) qWarning() << "[SubDiag:obs] job=" << impl.id << "incomplete SRT write failed code=" << int(status.code);
    }
    impl.fail(Status::error(ErrorCode::ShutdownIncomplete));
}
