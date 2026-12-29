#include "subtitle/service/obs_pipeline.h"

#include "subtitle/runtime/asr_backend.h"
#include "subtitle/service/pipeline_support.h"
#include "subtitle/service/subtitle_session.h"
#include "subtitle/tap/audio_tap.h"

#include <QCoreApplication>
#include <QDebug>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QSettings>
#include <QThread>
#include <QTimer>

#include <algorithm>
#include <map>
#include <new>
#include <utility>

namespace subtitle {
namespace detail {
bool defaultAsrEnginePresent(DefaultAsrBackendFactory &factory);
}

namespace {
struct ObsConfig {
    AsrBackendFactory *factory = nullptr;
    AsrExecutor executor = AsrExecutor::InProcess;
    LagPolicy lag;
};
struct ObsPipeline;

// Lives on the subtitle thread and owns the sessions there.
struct ObsWorker : QObject {
    ObsWorker() : timer(this)
    {
        timer.setInterval(20);
        connect(&timer, &QTimer::timeout, this, [this] { reap(); });
        timer.start();
    }
    QTimer timer;
    std::map<JobId, SubtitleSession *> sessions;

    void begin(ObsPipeline *receiver, PipelineJob job, ObsConfig config);
    void reap()
    {
        for (auto it = sessions.begin(); it != sessions.end();) {
            if (!it->second->isStopped()) { ++it; continue; }
            it->second->deleteLater();
            it = sessions.erase(it);
        }
    }
    SubtitleSession *find(JobId id) const
    {
        const auto it = sessions.find(id);
        return it == sessions.end() ? nullptr : it->second;
    }
    void finish(int timeoutMs)
    {
        QElapsedTimer elapsed;
        elapsed.start();
        for (auto &[id, session] : sessions) session->shutdown(false);
        while (!sessions.empty() && elapsed.elapsed() < timeoutMs) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
            QThread::msleep(1);
        }
        for (auto &[id, session] : sessions) {
            QCoreApplication::sendPostedEvents(session, QEvent::MetaCall);
            session->shutdown(true);
        }
        for (auto &[id, session] : sessions) delete session;
        sessions.clear();
        timer.stop();
    }
};

struct ObsPipeline final : QObject, SubtitlePipeline {
    ObsPipeline(SubtitleStatus &status, QThread &thread) : status(status), worker(new ObsWorker)
    {
        worker->moveToThread(&thread);
        connect(&thread, &QThread::finished, worker, &QObject::deleteLater);
    }
    SubtitleStatus &status;
    ObsWorker *worker;
    ObsConfig config;
    bool enginePresent = false, warnedInvalidLag = false;
    ServiceDiagnostics snapshot; // of the current recording
    std::string streamReason;

    void reload(const PipelineConfig &next) override
    {
        auto &settings = next.settings;
        config.factory = next.backends;
        config.executor = settings.value("asr/executor", "inproc").toString() == "child" ? AsrExecutor::ChildProcess : AsrExecutor::InProcess;
        auto &lag = config.lag;
        const int maxLagMs = settings.value("asr/maxLagMs", LagPolicy{}.maxLagMs).toInt();
        const int keepMs = settings.value("asr/keepMs", LagPolicy{}.keepMs).toInt();
        lag.maxLagMs = std::max({maxLagMs, lag.feedChunkMs + 1, 1000});
        lag.keepMs = std::clamp(keepMs, lag.feedChunkMs, lag.maxLagMs - 1);
        const bool invalidLag = maxLagMs != lag.maxLagMs || keepMs != lag.keepMs;
        if (invalidLag && !warnedInvalidLag)
            qWarning() << "[SubDiag:obs] clamped maxLagMs=" << lag.maxLagMs << "keepMs=" << lag.keepMs;
        warnedInvalidLag = invalidLag;
        auto *factory = dynamic_cast<DefaultAsrBackendFactory *>(config.factory);
        enginePresent = factory ? detail::defaultAsrEnginePresent(*factory) : config.factory != nullptr;
    }
    bool available() const override { return enginePresent; }
    QString restingState(bool off) const override { return !enginePresent ? "unavailable" : off ? "off" : "idle"; }

    void start(PipelineJob job) override
    {
        auto &request = job.request;
        const bool live = job.mode == "live";
        if (!live || request.language != "zh") request.stream.reset();
        streamReason = detail::dropStaleStream(job) ? "stale" : "";
        // Drafts come from the final model re-reading the open sentence: as accurate as the finals,
        // nothing extra to load.
        if (live && detail::subtitleSettings()->value("asr/draft", "rolling").toString() == "rolling") {
            request.stream.emplace();
            request.stream->engineId = request.engineId;
            request.stream->modelId = request.modelId;
            request.stream->kind = "rolling";
        }
        snapshot = {};
        status.clearLine();
        QMetaObject::invokeMethod(worker, [w = worker, this, job = std::move(job), config = config]() mutable {
            w->begin(this, std::move(job), config);
        }, Qt::QueuedConnection);
    }
    void stop(JobId id, bool finalized) override
    {
        if (status.level != 4) {
            status.state = finalized ? "finishing" : "idle";
            status.reason.clear();
        }
        status.clearLine();
        QMetaObject::invokeMethod(worker, [w = worker, id, finalized] {
            if (auto *session = w->find(id)) session->endRecording(finalized);
        }, Qt::QueuedConnection);
    }
    void cancel(JobId id) override
    {
        status.recording = false;
        status.clearLine();
        QMetaObject::invokeMethod(worker, [w = worker, id] {
            if (auto *session = w->find(id)) session->cancel();
        }, Qt::QueuedConnection);
    }
    void finish(int timeoutMs) override { worker->finish(timeoutMs); }
    ServiceDiagnostics diagnostics() const override
    {
        auto result = snapshot;
        if (!streamReason.empty()) result.streamFallbackReason = streamReason;
        return result;
    }
    void setGlossary(std::vector<GlossaryEntry> glossary) override
    {
        QMetaObject::invokeMethod(worker, [w = worker, id = status.current, words = std::move(glossary)] {
            if (auto *session = w->find(id)) session->setGlossary(words);
        }, Qt::QueuedConnection);
    }

    // ---- what the sessions report, back on the GUI thread ----
    void progress(JobId id, const QString &name, const ServiceDiagnostics &now)
    {
        if (id != status.current) return;
        snapshot = now;
        status.setDeliveredSplices(now.splices);
        if (name == "done" || name == "failed" || (!status.recording && name != "finishing") || status.state == "idle") return;
        const double total = now.received16k + now.backlogSamples48k / 3.0;
        const double fraction = total > 0 ? std::clamp(1.0 - now.lagSec * kAsrSampleRate / total, 0.0, 1.0) : 0;
        if (status.state == name && status.lag == now.lagSec && status.progress == fraction) return;
        status.state = name;
        status.lag = now.lagSec;
        status.reason = name == "lagging" ? QStringLiteral("识别跟不上，已跳过部分音频") : QString{};
        status.progress = fraction;
        status.jobProgress(id, status.state, int(status.progress * 100));
        status.changed();
    }
    void line(JobId id, const QString &solid, const QString &draft)
    {
        if (id != status.current || !status.recording) return;
        if (solid.isEmpty() && draft.isEmpty()) status.clearLine();
        else status.showLine(solid, draft);
    }
    void finished(JobId id, const QString &srt)
    {
        status.jobProgress(id, "done", 100);
        if (id != status.current) return;
        status.lastSrt = srt;
        status.state = "done";
        status.progress = 1;
        status.lag = 0;
        status.reason.clear();
        status.clearLine();
        status.changed();
    }
    void failed(JobId id, int code, const QString &message)
    {
        const auto failure = ErrorCode(code);
        const bool cancelled = failure == ErrorCode::JobCancelled || failure == ErrorCode::Cancelled;
        const bool unavailable = failure == ErrorCode::NotSupported || failure == ErrorCode::VadLoadFailed ||
            failure == ErrorCode::VadUnavailable || (code >= int(ErrorCode::EngineUnknown) && code <= int(ErrorCode::EngineCpuUnsupported));
        const auto name = cancelled ? "idle" : unavailable ? "unavailable" : "failed";
        status.jobProgress(id, name, id == status.current ? int(status.progress * 100) : 0);
        if (id != status.current) return;
        if (!cancelled) qWarning() << "[SubDiag:obs] job=" << id << "code=" << code << message;
        if (unavailable) status.available = false;
        status.state = name;
        status.level = cancelled ? 0 : 4;
        status.error = cancelled ? QString{} : failure == ErrorCode::ShutdownIncomplete ?
            QStringLiteral("字幕未完成，已保存恢复数据") : QStringLiteral("字幕处理失败（%1）").arg(code);
        status.reason = status.error;
        status.clearLine();
        status.changed();
    }
};

void ObsWorker::begin(ObsPipeline *receiver, PipelineJob job, ObsConfig config)
{
    const auto id = job.id;
    SubtitleSessionDeps deps;
    deps.lag = config.lag;
    deps.glossary = std::move(job.glossary);
    Status status;
    try {
        deps.backend = config.factory->create(config.executor, &status);
    } catch (const std::bad_alloc &) {
        status = Status::error(ErrorCode::OutOfMemory);
    } catch (...) {
        status = Status::error(ErrorCode::EngineLoadFailed);
    }
    if (!deps.backend) {
        job.tap->abort();
        QMetaObject::invokeMethod(receiver, [receiver, id, status] {
            receiver->failed(id, int(status.ok() ? ErrorCode::EngineLoadFailed : status.code),
                             QString::fromStdString(status.message));
        }, Qt::QueuedConnection);
        return;
    }
    auto *session = new SubtitleSession(id, std::move(deps), this);
    sessions.emplace(id, session);
    connect(session, &SubtitleSession::stateChanged, session, [session, receiver](JobId job, QString name, double) {
        QMetaObject::invokeMethod(receiver, [receiver, job, name, snapshot = session->diagnostics()] {
            receiver->progress(job, name, snapshot);
        }, Qt::QueuedConnection);
    });
    connect(session, &SubtitleSession::finished, receiver, &ObsPipeline::finished);
    connect(session, &SubtitleSession::failed, receiver, &ObsPipeline::failed);
    if (job.mode == "live") connect(session, &SubtitleSession::currentSplitChanged, receiver, &ObsPipeline::line);
    session->start(job.video, std::move(job.tap), std::move(job.request), {}, job.live);
}
} // namespace

std::unique_ptr<SubtitlePipeline> createObsPipeline(SubtitleStatus &status, QThread &thread)
{
    return std::make_unique<ObsPipeline>(status, thread);
}
} // namespace subtitle
