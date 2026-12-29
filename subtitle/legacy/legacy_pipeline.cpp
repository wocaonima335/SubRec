#include "subtitle/legacy/legacy_pipeline.h"

#include "subtitle/legacy/ingest_worker.h"
#include "subtitle/legacy/pcm_spool.h"
#include "subtitle/legacy/asr_host_client_factory.h"
#include "subtitle/legacy/recording_health.h"
#include "subtitle/service/pipeline_support.h"
#include "subtitle/legacy/subtitle_job_runner.h"
#include "subtitle/tap/audio_tap.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QStringList>
#include <QThread>
#include <QTimer>

#include <algorithm>
#include <atomic>
#include <map>
#include <optional>
#include <utility>

namespace subtitle {
namespace detail {
std::string runnerStreamFallbackReason(const SubtitleJobRunner *runner, uint64_t job);
}

namespace {
using detail::finishLog;
using detail::FinishTrace;

QString hostPath()
{
    auto path = detail::testHook("SUBREC_TEST_ASR_EXE");
    if (!path.isEmpty()) return path;
    path = QCoreApplication::applicationDirPath() + "/asr/subrec-asr";
#ifdef Q_OS_WIN
    path += ".exe";
#endif
    return path;
}
struct IngestDiagnostics {
    std::atomic<qint64> committed{0}, written{0}, sampledUtcMs{0};
    std::atomic<quint64> deliveredSplices{0};
};
struct Ingest {
    std::shared_ptr<AudioTap> tap;
    std::shared_ptr<PcmSpool> spool;
    std::unique_ptr<IngestWorker> worker;
    bool ended = false, finalized = false, reportedError = false;
    bool joinWaiting = false;
    std::shared_ptr<IngestDiagnostics> diagnostic;
    QElapsedTimer joinElapsed;
};

// Created and destroyed on the subtitle thread. All disk and ingest joins happen here.
struct LegacyWorker : QObject {
    LegacyWorker(SubtitleJobRunner *runner) : QObject(runner), runner(runner), timer(this)
    {
        timer.setInterval(20);
        connect(&timer, &QTimer::timeout, this, [this] { poll(); });
        timer.start();
    }
    SubtitleJobRunner *runner;
    SteadyClock clock;
    QTimer timer;
    std::map<JobId, Ingest> ingests;

    void begin(PipelineJob job, std::shared_ptr<IngestDiagnostics> diagnostic)
    {
        const auto id = job.id;
        Ingest in; in.diagnostic = std::move(diagnostic); in.tap = job.tap; in.spool = std::make_shared<PcmSpool>();
        auto path = std::filesystem::u8path(job.video.toUtf8().toStdString()); path.replace_extension(".subtitle.wav");
        auto st = in.spool->create(path);
        if (st.ok()) { in.worker = std::make_unique<IngestWorker>(job.tap, in.spool, clock); st = in.worker->start(); }
        if (!st.ok()) { job.tap->abort(); emit runner->jobFailed(id, int(st.code), QString::fromStdString(st.message)); return; }
        ingests.emplace(id, std::move(in)); runner->setLiveConfig(job.live);
        runner->submit(id, job.video, QString::fromStdString(path.u8string()), job.request, {}, job.mode == "live");
    }
    void poll()
    {
        for (auto it = ingests.begin(); it != ingests.end();) {
            auto &[id, in] = *it;
            in.diagnostic->deliveredSplices.store(in.worker->stats().splices, std::memory_order_relaxed);
            in.diagnostic->committed.store(in.spool->committedSamples(), std::memory_order_relaxed);
            in.diagnostic->written.store(in.spool->writtenSamples(), std::memory_order_relaxed);
            in.diagnostic->sampledUtcMs.store(QDateTime::currentMSecsSinceEpoch(), std::memory_order_relaxed);
            const auto splice = in.spool->takeSplice();
            runner->notifyCommitted(id, in.spool->committedSamples());
            if (splice >= 0) runner->notifySplice(id, splice);
            auto error = in.worker->lastError();
            if (!error.ok() && !in.reportedError) {
                in.reportedError = true; runner->cancelJob(id);
                emit runner->levelChanged(id, 4, "spool"); emit runner->jobFailed(id, int(error.code), QString::fromStdString(error.message));
            }
            if (in.ended && !in.joinWaiting) {
                in.joinWaiting = true; in.joinElapsed.start();
                finishLog(id, "ingest join(0) first-wait") << "committed=" << in.spool->committedSamples()
                                                         << "written=" << in.spool->writtenSamples();
            }
            if (in.ended && in.worker->join(std::chrono::milliseconds(0))) {
                finishLog(id, "ingest join(0) success") << "waitMs=" << in.joinElapsed.elapsed()
                    << "committed=" << in.spool->committedSamples() << "written=" << in.spool->writtenSamples();
                in.diagnostic->committed.store(in.spool->committedSamples(), std::memory_order_relaxed);
                in.diagnostic->written.store(in.spool->writtenSamples(), std::memory_order_relaxed);
                in.diagnostic->deliveredSplices.store(in.worker->stats().splices, std::memory_order_relaxed);
                in.diagnostic->sampledUtcMs.store(QDateTime::currentMSecsSinceEpoch(), std::memory_order_relaxed);
                // publish/finalize happened before the successful join.
                runner->notifyCommitted(id, in.spool->committedSamples());
                const auto lastSplice = in.spool->takeSplice(); if (lastSplice >= 0) runner->notifySplice(id, lastSplice);
                runner->finishJob(id, in.spool->committedSamples(), in.finalized && !in.reportedError);
                it = ingests.erase(it);
            } else ++it;
        }
    }
    void end(JobId id, bool finalized)
    {
        FinishTrace trace(id, "ServiceWorker end");
        auto it = ingests.find(id); if (it == ingests.end()) return;
        it->second.ended = true; it->second.finalized = finalized;
        // RecordingAudioHook's end is after the producer has stopped.
        finishLog(id, "tap finish start");
        it->second.tap->finish();
        finishLog(id, "tap finish end"); poll();
    }
    void finish(int timeoutMs)
    {
        QElapsedTimer elapsed; elapsed.start();
        // An active recording has no successful MP4 finalization yet. Drain it
        // without inventing endRecording(false), so Runner marks it incomplete.
        for (auto &[id, in] : ingests) in.tap->finish();
        for (auto &[id, in] : ingests) {
            in.worker->join(std::chrono::milliseconds(std::max(0, timeoutMs - int(elapsed.elapsed()))));
            runner->notifyCommitted(id, in.spool->committedSamples());
            if (in.ended) runner->finishJob(id, in.spool->committedSamples(), in.finalized);
        }
        runner->shutdown(std::max(0, timeoutMs - int(elapsed.elapsed())));
        timer.stop();
        for (auto &[id, in] : ingests) { in.tap->abort(); in.worker->requestStop(); }
        ingests.clear();
    }
};

struct LegacyPipeline final : QObject, SubtitlePipeline {
    LegacyPipeline(SubtitleStatus &status, QThread &thread) : status(status)
    {
        QStringList args;
        if (const auto fake = detail::testHook("SUBREC_TEST_ASR_FAKE"); !fake.isEmpty()) args << "--engine=fake" << "--fake=" + fake;
        factory = std::make_unique<DefaultAsrHostClientFactory>(hostPath(), args);
        runner = new SubtitleJobRunner(factory.get());
        worker = new LegacyWorker(runner);
        runnerDiagnostic = runnerProgressDiagnostics(runner);
        runner->moveToThread(&thread);
        connect(&thread, &QThread::finished, runner, &QObject::deleteLater);
        connect(runner, &SubtitleJobRunner::stateChanged, this, &LegacyPipeline::stateChanged);
        connect(runner, &SubtitleJobRunner::jobFinished, this, &LegacyPipeline::finished);
        connect(runner, &SubtitleJobRunner::jobFailed, this, &LegacyPipeline::failed);
        connect(runner, &SubtitleJobRunner::levelChanged, this, &LegacyPipeline::levelChanged);
        connect(runner, &SubtitleJobRunner::currentSplitChanged, this, [this](JobId id, QString solid, QString draft) {
            if (id == this->status.current) this->status.queueLine(solid, draft);
        });
    }
    SubtitleStatus &status;
    std::unique_ptr<DefaultAsrHostClientFactory> factory; // outlives the runner, which goes with the thread
    SubtitleJobRunner *runner;
    LegacyWorker *worker;
    bool closing = false;
    std::string streamReason; // of the current recording, when known on this side
    std::shared_ptr<IngestDiagnostics> diagnostic = std::make_shared<IngestDiagnostics>();
    std::shared_ptr<const RunnerProgressDiagnostics> runnerDiagnostic;

    void reload(const PipelineConfig &config) override
    {
        QMetaObject::invokeMethod(runner, [r = runner, live = config.live] { r->setLiveConfig(live); }, Qt::QueuedConnection);
    }
    bool available() const override { return QFileInfo::exists(hostPath()); }
    QString restingState(bool off) const override { return off ? "off" : available() ? "idle" : "unavailable"; }

    void start(PipelineJob job) override
    {
        streamReason = detail::dropStaleStream(job) ? "stale" : "";
        diagnostic = std::make_shared<IngestDiagnostics>();
        if (job.mode == "after") status.level = 3;
        status.queueLine({}, {});
        QMetaObject::invokeMethod(runner, [w = worker, job = std::move(job), d = diagnostic]() mutable { w->begin(std::move(job), d); }, Qt::QueuedConnection);
    }
    void stop(JobId id, bool finalized) override
    {
        status.state = finalized ? "finishing" : "idle";
        QMetaObject::invokeMethod(runner, [w = worker, id, finalized] { w->end(id, finalized); }, Qt::QueuedConnection);
    }
    void cancel(JobId id) override
    {
        QMetaObject::invokeMethod(runner, [r = runner, id] { r->cancelJob(id); }, Qt::QueuedConnection);
    }
    void prepareShutdown() override
    {
        if (status.current && streamReason.empty()) streamReason = detail::runnerStreamFallbackReason(runner, status.current);
        closing = true;
    }
    void finish(int timeoutMs) override { worker->finish(timeoutMs); }
    void onRecorderHealth(const RecorderHealth &health, const RecordingEvidence *evidence) override
    {
        if (!evidence) QMetaObject::invokeMethod(runner, [r = runner, health] { r->onHealthSample(health); }, Qt::QueuedConnection);
        else QMetaObject::invokeMethod(runner, [r = runner, health, seen = *evidence] { r->onHealthSample(health, seen); }, Qt::QueuedConnection);
    }
    void restoreLive(JobId id) override
    {
        QMetaObject::invokeMethod(runner, [r = runner, id] { r->restoreLive(id); }, Qt::QueuedConnection);
    }
    ServiceDiagnostics diagnostics() const override
    {
        ServiceDiagnostics result;
        result.committed16k = diagnostic->committed.load(std::memory_order_relaxed);
        result.written16k = diagnostic->written.load(std::memory_order_relaxed);
        result.sampledUtcMs = diagnostic->sampledUtcMs.load(std::memory_order_relaxed);
        if (runnerDiagnostic->job.load(std::memory_order_acquire) == status.current) {
            const auto &r = *runnerDiagnostic;
            result.lastProgressUtcMs = r.lastProgressUtcMs.load(std::memory_order_relaxed);
            result.streamN = r.streamN.load(std::memory_order_relaxed);
            result.streamLagMaxSec = r.streamLagMaxSec.load(std::memory_order_relaxed);
            result.streamRevisions = r.streamRevisions.load(std::memory_order_relaxed);
            result.streamKills = r.streamKills.load(std::memory_order_relaxed);
        }
        if (!streamReason.empty()) result.streamFallbackReason = streamReason;
        else if (!closing && status.current) result.streamFallbackReason = detail::runnerStreamFallbackReason(runner, status.current);
        return result;
    }

    // ---- what the runner reports, back on the GUI thread ----
    void stateChanged(quint64 id, int state, double progress, double lag)
    {
        const auto name = state == 2 ? "finishing" : state == 3 ? "done" : state == 4 ? "failed" : state == 5 ? "unavailable" : status.level == 2 ? "lagging" : "live";
        status.jobProgress(id, name, int(progress * 100));
        if (id != status.current) return;
        if (state >= 3) status.setDeliveredSplices(diagnostic->deliveredSplices.load(std::memory_order_acquire));
        status.state = name; status.progress = progress; status.lag = lag;
        if (state == 5) status.available = false;
        status.changed();
    }
    void finished(quint64 id, const QString &srt)
    {
        status.jobProgress(id, "done", 100);
        if (id != status.current) return;
        status.lastSrt = srt; status.state = "done"; status.progress = 1; status.lag = 0;
        status.queueLine({}, {});
        status.changed();
    }
    void failed(quint64 id, int code, const QString &)
    {
        if (id != status.current) return;
        if (code == int(ErrorCode::JobPoisonSegment)) {
            status.error = QStringLiteral("有一段音频识别失败，已跳过");
            status.changed();
            return;
        }
        if (code == int(ErrorCode::JobCancelled)) status.state = "idle";
        else if (code == 300 || code == 301 || code == 303 || code == 305 || code == 700 || code == 701 || code == 704 || code == 710 || code == 711) { status.state = "unavailable"; status.available = false; }
        else status.state = "failed";
        status.error = code == int(ErrorCode::ShutdownIncomplete) ? QStringLiteral("字幕未完成，已保存恢复数据") : QStringLiteral("字幕处理失败（%1）").arg(code);
        status.queueLine({}, {});
        status.jobProgress(id, status.state, int(status.progress * 100));
        status.changed();
    }
    void levelChanged(JobId id, int l, const QString &why)
    {
        if (id != status.current) return;
        status.level = l;
        status.reason = why == "oom" ? QStringLiteral("内存不足") : why == "rec" ? QStringLiteral("优先保证录制流畅") : why == "spool" ? QStringLiteral("字幕音频写入失败") : l == 3 ? QStringLiteral("录完后生成") : l == 2 ? QStringLiteral("字幕正在追赶") : l == 1 ? QStringLiteral("仅显示完整句子") : QString{};
        if (l >= 2) status.queueLine({}, {});
        if (status.state == "live" || status.state == "lagging") status.state = l == 2 ? "lagging" : l == 4 ? "failed" : "live";
        status.changed();
    }
};
} // namespace

std::unique_ptr<SubtitlePipeline> createLegacyPipeline(SubtitleStatus &status, QThread &thread)
{
    return std::make_unique<LegacyPipeline>(status, thread);
}
} // namespace subtitle
