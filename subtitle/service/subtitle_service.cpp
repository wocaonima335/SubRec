// M0 桩：SubtitleService 与 SubtitleJobRunner。真实实现归工作包 D；实现时拆成
// subtitle_service.cpp / subtitle_job_runner.cpp 并删除本文件。
// 桩行为：available=false、state="unavailable"；beginRecording 返回 nullptr（录制照常，不做字幕）。
// Package D: the preceding comments describe the replaced M0 stub.
// ---- SubtitleService ----
#include "subtitle/service/subtitle_service.h"
#include "subtitle/service/subtitle_diagnostics.h"
#include <atomic>
#include "subtitle/service/subtitle_job_runner.h"
#include "subtitle/service/subtitle_session.h"
#include "subtitle/service/word_packs.h"
#include "subtitle/core/diagnostic_log.h"
#include "subtitle/live/recording_health.h"
#include "subtitle/host/asr_host_client_factory.h"
#include "subtitle/audio/ingest_worker.h"
#include "subtitle/audio/pcm_spool.h"
#include "subtitle/tap/audio_tap.h"
#include "capture/test_hook_gate.h"
#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QEventLoop>
#include <QFileInfo>
#include <QProcess>
#include <QSettings>
#include <QSignalBlocker>
#include <QStandardPaths>
#include <QThread>
#include <QTimer>
#include <QElapsedTimer>
#include <QVariant>
#include <algorithm>
#include <iterator>
#include <map>

namespace subtitle::detail {
std::string runnerStreamFallbackReason(const SubtitleJobRunner *runner, uint64_t job);
bool defaultAsrEnginePresent(DefaultAsrBackendFactory &factory);
}

namespace {
using namespace subtitle;
inline QDebug finishLog(quint64 job, const char *event)
{
    return qInfo() << "[SubDiag:finish] utcMs=" << QDateTime::currentMSecsSinceEpoch()
                   << "job=" << job << event;
}
struct FinishTrace {
    quint64 job;
    const char *event;
    QElapsedTimer elapsed;
    FinishTrace(quint64 id, const char *name) : job(id), event(name) {
        elapsed.start(); finishLog(job, event) << "enter";
    }
    ~FinishTrace() { finishLog(job, event) << "exit elapsedMs=" << elapsed.elapsed(); }
};
QString hook(const char *name) { auto value = capture::test::hookEnvironment(name); return value ? QString::fromUtf8(value) : QString{}; }
std::unique_ptr<QSettings> settings() {
    auto ini = hook("SUBREC_TEST_ASR_SETTINGS");
    if (!ini.isEmpty()) return std::make_unique<QSettings>(ini, QSettings::IniFormat);
    return std::make_unique<QSettings>("SubRec", "SubRec");
}
QString wordPackFolder() {
    const auto chosen = settings()->value("asr/wordPackDir").toString();
    return chosen.isEmpty() ? QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + "/wordlists" : chosen;
}
QString hostPath() {
    auto path = hook("SUBREC_TEST_ASR_EXE");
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
struct ServiceState;
struct ObsConfig {
    AsrBackendFactory *factory = nullptr;
    AsrExecutor executor = AsrExecutor::InProcess;
    LagPolicy lag;
};
// Created and destroyed on the subtitle thread. All disk and ingest joins happen here.
struct ServiceWorker : QObject {
    ServiceWorker(SubtitleJobRunner *runner) : QObject(runner), runner(runner), timer(this) {
        timer.setInterval(20);
        connect(&timer, &QTimer::timeout, this, [this] { poll(); }); timer.start();
    }
    SubtitleJobRunner *runner;
    SteadyClock clock;
    QTimer timer;
    std::map<JobId, Ingest> ingests;
    std::map<JobId, SubtitleSession *> sessions;
    void beginObs(ServiceState *receiver, JobId id, QString video, std::shared_ptr<AudioTap> tap,
                  EngineRequest request, LiveConfig live, ObsConfig config, bool realtime,
                  std::vector<GlossaryEntry> glossary);
    void cancel(JobId id) {
        if (auto it = sessions.find(id); it != sessions.end()) it->second->cancel();
        else runner->cancelJob(id);
    }
    void begin(JobId id, QString video, std::shared_ptr<AudioTap> tap, EngineRequest request, LiveConfig live, bool realtime, std::shared_ptr<IngestDiagnostics> diagnostic) {
        Ingest in; in.diagnostic = std::move(diagnostic); in.tap = tap; in.spool = std::make_shared<PcmSpool>();
        auto path = std::filesystem::u8path(video.toUtf8().toStdString()); path.replace_extension(".subtitle.wav");
        auto st = in.spool->create(path);
        if (st.ok()) { in.worker = std::make_unique<IngestWorker>(tap, in.spool, clock); st = in.worker->start(); }
        if (!st.ok()) { tap->abort(); emit runner->jobFailed(id, int(st.code), QString::fromStdString(st.message)); return; }
        ingests.emplace(id, std::move(in)); runner->setLiveConfig(live);
        runner->submit(id, video, QString::fromStdString(path.u8string()), request, {}, realtime);
    }
    void poll() {
        for (auto it = sessions.begin(); it != sessions.end();) {
            if (!it->second->isStopped()) { ++it; continue; }
            it->second->deleteLater();
            it = sessions.erase(it);
        }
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
    void end(JobId id, bool finalized) {
        if (auto it = sessions.find(id); it != sessions.end()) {
            it->second->endRecording(finalized);
            return;
        }
        FinishTrace trace(id, "ServiceWorker end");
        auto it = ingests.find(id); if (it == ingests.end()) return;
        it->second.ended = true; it->second.finalized = finalized;
        // RecordingAudioHook's end is after the producer has stopped.
        finishLog(id, "tap finish start");
        it->second.tap->finish();
        finishLog(id, "tap finish end"); poll();
    }
    void shutdown(int timeoutMs) {
        QElapsedTimer elapsed; elapsed.start();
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
struct ServiceState : QObject {
    explicit ServiceState(SubtitleService *q) : QObject(q), q(q), lineTimer(this) {
        qRegisterSubtitleMetaTypes();
        diagnostic::sink.store(+[](const char *line) { qInfo().noquote() << line; }, std::memory_order_release);
        auto args = QStringList{}; auto fake = hook("SUBREC_TEST_ASR_FAKE");
        if (!fake.isEmpty()) args << "--engine=fake" << "--fake=" + fake;
        factory = std::make_unique<DefaultAsrHostClientFactory>(hostPath(), args);
        runner = new SubtitleJobRunner(factory.get());
        worker = new ServiceWorker(runner);
        runnerDiagnostic = runnerProgressDiagnostics(runner);
        runner->moveToThread(&thread); thread.setObjectName("subtitle");
        connect(&thread, &QThread::finished, runner, &QObject::deleteLater);
        connect(runner, &SubtitleJobRunner::stateChanged, this, [this](quint64 id, int state, double progress, double lag) {
            const auto name = state == 2 ? "finishing" : state == 3 ? "done" : state == 4 ? "failed" : state == 5 ? "unavailable" : level == 2 ? "lagging" : "live";
            emit this->q->jobProgress(videos[id], name, int(progress * 100));
            if (id != current) return;
            if (state >= 3) {
                this->q->setProperty("subrecDeliveredSplices",
                                    QVariant::fromValue<qulonglong>(this->diagnostic->deliveredSplices.load(std::memory_order_acquire)));
                if (currentObs) clearCurrentLine();
            }
            this->state = name; this->progress = progress; this->lag = lag;
            if (state == 5) available = false;
            emit this->q->changed();
        });
        connect(runner, &SubtitleJobRunner::jobFinished, this, &ServiceState::finished);
        connect(runner, &SubtitleJobRunner::jobFailed, this, [this](quint64 id, int code, const QString &) {
            if (id != current) return;
            if (code == int(ErrorCode::JobPoisonSegment)) {
                error = QStringLiteral("有一段音频识别失败，已跳过");
                if (currentObs) clearCurrentLine();
                emit this->q->changed();
                return;
            }
            if (code == int(ErrorCode::JobCancelled)) state = "idle";
            else if (code == 300 || code == 301 || code == 303 || code == 305 || code == 700 || code == 701 || code == 704 || code == 710 || code == 711) { state = "unavailable"; available = false; }
            else state = "failed";
            error = code == int(ErrorCode::ShutdownIncomplete) ? QStringLiteral("字幕未完成，已保存恢复数据") : QStringLiteral("字幕处理失败（%1）").arg(code);
            if (currentObs) clearCurrentLine();
            else { pendingConfirmed.clear(); pendingTentative.clear(); }
            emit this->q->jobProgress(videos[id], state, int(progress * 100)); emit this->q->changed();
        });
        connect(runner, &SubtitleJobRunner::currentSplitChanged, this, [this](JobId id, QString c, QString t) {
            if (id != current) return;
            if (currentObs && c.isEmpty() && t.isEmpty()) {
                clearCurrentLine();
                return;
            }
            pendingConfirmed = c; pendingTentative = t;
        });
        connect(runner, &SubtitleJobRunner::levelChanged, this, [this](JobId id, int l, QString why) {
            if (id != current) return; level = l;
            reason = why == "oom" ? QStringLiteral("内存不足") : why == "rec" ? QStringLiteral("优先保证录制流畅") : why == "spool" ? QStringLiteral("字幕音频写入失败") : l == 3 ? QStringLiteral("录完后生成") : l == 2 ? QStringLiteral("字幕正在追赶") : l == 1 ? QStringLiteral("仅显示完整句子") : QString{};
            if (l >= 2) {
                if (currentObs) clearCurrentLine();
                else { pendingConfirmed.clear(); pendingTentative.clear(); }
            }
            if (state == "live" || state == "lagging") state = l == 2 ? "lagging" : l == 4 ? "failed" : "live";
            emit this->q->changed();
        });
        lineTimer.setTimerType(Qt::PreciseTimer); lineTimer.setInterval(250);
        connect(&lineTimer, &QTimer::timeout, this, [this] {
            if (confirmed == pendingConfirmed && tentative == pendingTentative) return;
            publishPendingLine();
        });
        QObject::connect(&packs, &WordPacks::changed, this, [this] {
            applyGlossary();
            emit this->q->wordPacksChanged();
        });
        lineTimer.start(); thread.start();
    }
    ~ServiceState() override {
        if (thread.isRunning()) {
            if (!closing) {
                auto w = worker; auto t = &thread;
                QMetaObject::invokeMethod(runner, [w, t] { w->shutdown(3000); t->quit(); }, Qt::QueuedConnection);
            }
            thread.wait(); // teardown only; endRecording/shutdown never wait on the GUI thread
        }
    }
    void finished(JobId id, QString srt) {
        emit q->jobProgress(videos[id], "done", 100);
        if (id != current) return;
        lastSrt = srt; state = "done"; progress = 1; lag = 0;
        if (currentObs) {
            reason.clear();
            clearCurrentLine();
        } else {
            pendingConfirmed.clear(); pendingTentative.clear();
        }
        emit q->changed();
    }
    void obsProgress(JobId id, const QString &name, const ServiceDiagnostics &snapshot) {
        if (id != current) return;
        obsDiagnostic = snapshot;
        q->setProperty("subrecDeliveredSplices", QVariant::fromValue<qulonglong>(snapshot.splices));
        if (name == "done" || name == "failed" || (!recording && name != "finishing") || state == "idle") return;
        const double total = snapshot.received16k + snapshot.backlogSamples48k / 3.0;
        const double fraction = total > 0 ? std::clamp(1.0 - snapshot.lagSec * kAsrSampleRate / total, 0.0, 1.0) : 0;
        if (state == name && lag == snapshot.lagSec && progress == fraction) return;
        state = name;
        lag = snapshot.lagSec;
        reason = name == "lagging" ? QStringLiteral("识别跟不上，已跳过部分音频") : QString{};
        progress = fraction;
        emit q->jobProgress(videos[id], state, int(progress * 100));
        emit q->changed();
    }
    void obsFailed(JobId id, int code, const QString &message) {
        const auto failure = ErrorCode(code);
        const bool cancelled = failure == ErrorCode::JobCancelled || failure == ErrorCode::Cancelled;
        const bool unavailable = failure == ErrorCode::NotSupported || failure == ErrorCode::VadLoadFailed ||
            failure == ErrorCode::VadUnavailable || (code >= int(ErrorCode::EngineUnknown) && code <= int(ErrorCode::EngineCpuUnsupported));
        const auto name = cancelled ? "idle" : unavailable ? "unavailable" : "failed";
        emit q->jobProgress(videos[id], name, id == current ? int(progress * 100) : 0);
        if (id != current) return;
        if (!cancelled) qWarning() << "[SubDiag:obs] job=" << id << "code=" << code << message;
        if (unavailable) available = false;
        state = name; level = cancelled ? 0 : 4;
        error = cancelled ? QString{} : failure == ErrorCode::ShutdownIncomplete ?
            QStringLiteral("字幕未完成，已保存恢复数据") : QStringLiteral("字幕处理失败（%1）").arg(code);
        reason = error;
        clearCurrentLine(); emit q->changed();
    }
    void publishPendingLine() {
        if (confirmed == pendingConfirmed && tentative == pendingTentative) return;
        confirmed = pendingConfirmed; tentative = pendingTentative;
        linePublished.start();
        emit q->currentLineChanged();
    }
    void clearCurrentLine() {
        pendingConfirmed.clear(); pendingTentative.clear();
        if (confirmed.isEmpty() && tentative.isEmpty()) return;
        confirmed.clear(); tentative.clear();
        emit q->currentLineChanged();
    }
    SubtitleService *q;
    std::unique_ptr<DefaultAsrHostClientFactory> factory;
    QThread thread; SubtitleJobRunner *runner = nullptr; ServiceWorker *worker = nullptr;
    QTimer lineTimer;
    QElapsedTimer linePublished;
    JobId current = 0;
    std::map<JobId, QString> videos;
    std::map<JobId, std::string> serviceStreamReason;
    bool available = false, closing = false, recording = false;
    bool useObs = true, currentObs = false, warnedInvalidLag = false;
    ObsConfig obs;
    ServiceDiagnostics obsDiagnostic;
    QString mode = "off", state = "off", lastSrt, error, video, confirmed, tentative, pendingConfirmed, pendingTentative, reason;
    double progress = 0, lag = 0; int level = 0;
    std::shared_ptr<IngestDiagnostics> diagnostic = std::make_shared<IngestDiagnostics>();
    std::shared_ptr<const RunnerProgressDiagnostics> runnerDiagnostic;
    EngineRequest request; LiveConfig live;
    std::vector<GlossaryEntry> glossary; // the user's own words first, then the enabled word packs
    WordPacks packs{wordPackFolder()};
    void applyGlossary() {
        glossary = parseGlossary(settings()->value("asr/glossary").toString().toStdString());
        for (auto &entry : glossary) entry.priority = 1;
        auto more = packs.entries();
        glossary.insert(glossary.end(), std::make_move_iterator(more.begin()), std::make_move_iterator(more.end()));
        if (recording && currentObs)
            QMetaObject::invokeMethod(worker, [w = worker, id = current, words = glossary] {
                if (auto it = w->sessions.find(id); it != w->sessions.end()) it->second->setGlossary(words);
            }, Qt::QueuedConnection);
    }
    SubtitleService::EngineRequestProvider engineRequestProvider;
};
void ServiceWorker::beginObs(ServiceState *receiver, JobId id, QString video, std::shared_ptr<AudioTap> tap,
                             EngineRequest request, LiveConfig live, ObsConfig config, bool realtime,
                             std::vector<GlossaryEntry> glossary)
{
    SubtitleSessionDeps deps;
    deps.lag = config.lag;
    deps.glossary = std::move(glossary);
    Status status;
    try {
        deps.backend = config.factory->create(config.executor, &status);
    } catch (const std::bad_alloc &) {
        status = Status::error(ErrorCode::OutOfMemory);
    } catch (...) {
        status = Status::error(ErrorCode::EngineLoadFailed);
    }
    if (!deps.backend) {
        tap->abort();
        QMetaObject::invokeMethod(receiver, [receiver, id, status] {
            receiver->obsFailed(id, int(status.ok() ? ErrorCode::EngineLoadFailed : status.code),
                                QString::fromStdString(status.message));
        }, Qt::QueuedConnection);
        return;
    }
    auto *session = new SubtitleSession(id, std::move(deps), this);
    sessions.emplace(id, session);
    connect(session, &SubtitleSession::stateChanged, session, [session, receiver](JobId job, QString name, double) {
        QMetaObject::invokeMethod(receiver, [receiver, job, name, snapshot = session->diagnostics()] {
            receiver->obsProgress(job, name, snapshot);
        }, Qt::QueuedConnection);
    });
    connect(session, &SubtitleSession::finished, receiver, &ServiceState::finished);
    connect(session, &SubtitleSession::failed, receiver, &ServiceState::obsFailed);
    if (realtime) {
        connect(session, &SubtitleSession::currentSplitChanged, receiver, [receiver](JobId job, QString solid, QString draft) {
            if (job != receiver->current || !receiver->recording) return;
            if (solid.isEmpty() && draft.isEmpty()) {
                receiver->clearCurrentLine();
                return;
            }
            receiver->pendingConfirmed = solid;
            receiver->pendingTentative = draft;
            // Still at most 4 Hz, but the first change after a quiet interval shows at once.
            if (!receiver->linePublished.isValid()
                || receiver->linePublished.elapsed() >= receiver->lineTimer.interval())
                receiver->publishPendingLine();
        });
    }
    session->start(video, std::move(tap), std::move(request), {}, live);
}
ServiceState *stateOf(const SubtitleService *q) { for (auto c : q->children()) if (auto s = dynamic_cast<ServiceState *>(c)) return s; Q_UNREACHABLE(); }
}
SubtitleService::SubtitleService(QObject *parent) : QObject(parent) { new ServiceState(this); reloadSettings(); }
SubtitleService::~SubtitleService() { delete stateOf(this); }
void SubtitleService::reloadSettings() {
    auto s = stateOf(this); if (s->closing) return;
    auto cfg = settings(); s->mode = cfg->value("asr/mode", "off").toString();
    s->request.engineId = cfg->value("asr/engineId", "sherpa-onnx").toString().toStdString();
    s->request.modelId = cfg->value("asr/modelId", "sensevoice-small").toString().toStdString();
    s->request.modelDir = std::filesystem::u8path(cfg->value("asr/modelDir").toString().toUtf8().toStdString());
    s->request.language = cfg->value("asr/language", "zh").toString().toStdString();
    s->request.vad.speechPadMs = std::clamp(cfg->value("asr/speechPadMs", 150).toInt(), 0, 1000);
    s->request.threads = std::clamp(cfg->value("asr/threads", defaultAsrThreads(QThread::idealThreadCount())).toInt(), 1, 4);
    {
        const QSignalBlocker quiet(s->packs); // one update below covers both
        s->packs.setEnabled(cfg->value("asr/wordPacks").toStringList());
    }
    s->applyGlossary();
    s->live.partialIntervalMs = std::max(0, cfg->value("asr/partialIntervalMs", 600).toInt());
    s->live.maxSegmentMs = std::max(100, cfg->value("asr/maxSegmentMs", 10000).toInt());
    s->live.agreementN = std::clamp(cfg->value("asr/agreementN", 3).toInt(), 2, 3);
    s->live.confirmGuardMs = std::max(0, cfg->value("asr/confirmGuardMs", 300).toInt());
    s->live.threadsWhileRecording = std::min(s->request.threads, QThread::idealThreadCount() > 4 ? 2 : 1);
    const bool injectedHostOnly = !s->obs.factory && (!hook("SUBREC_TEST_ASR_EXE").isEmpty() || !hook("SUBREC_TEST_ASR_FAKE").isEmpty());
    s->useObs = cfg->value("asr/pipeline", injectedHostOnly ? "legacy" : "obs").toString() != "legacy";
    s->obs.executor = cfg->value("asr/executor", "inproc").toString() == "child" ? AsrExecutor::ChildProcess : AsrExecutor::InProcess;
    auto &lag = s->obs.lag;
    const int maxLagMs = cfg->value("asr/maxLagMs", LagPolicy{}.maxLagMs).toInt();
    const int keepMs = cfg->value("asr/keepMs", LagPolicy{}.keepMs).toInt();
    lag.maxLagMs = std::max({maxLagMs, lag.feedChunkMs + 1, 1000});
    lag.keepMs = std::clamp(keepMs, lag.feedChunkMs, lag.maxLagMs - 1);
    const bool invalidLag = s->useObs && (maxLagMs != lag.maxLagMs || keepMs != lag.keepMs);
    if (invalidLag && !s->warnedInvalidLag)
        qWarning() << "[SubDiag:obs] clamped maxLagMs=" << lag.maxLagMs << "keepMs=" << lag.keepMs;
    s->warnedInvalidLag = invalidLag;
    if (s->useObs) {
        auto *factory = dynamic_cast<DefaultAsrBackendFactory *>(s->obs.factory);
        s->available = factory ? detail::defaultAsrEnginePresent(*factory) : s->obs.factory != nullptr;
    } else {
        s->available = QFileInfo::exists(hostPath());
    }
    if (!s->recording && s->state != "finishing") {
        if (s->mode == "off" && (!s->useObs || s->available)) s->state = "off";
        else s->state = s->available ? "idle" : "unavailable";
    }
    auto runner = s->runner; auto live = s->live;
    QMetaObject::invokeMethod(runner, [runner, live] { runner->setLiveConfig(live); }, Qt::QueuedConnection);
    emit changed();
}
std::shared_ptr<AudioTap> SubtitleService::beginRecording(const std::filesystem::path &path) noexcept {
    try {
        auto s = stateOf(this); if (s->closing || s->mode == "off" || !s->available || s->recording) return {};
        s->packs.reload(); // files that changed while nothing was watching
        auto request = s->request;
        if (s->engineRequestProvider) {
            if (auto provided = s->engineRequestProvider(QString::fromStdString(s->request.modelId));
                provided && !provided->engineId.empty()) {
                request = std::move(*provided);
                // ModelManager resolves the installed model; these existing user
                // settings remain owned by Service. Keep other provider fields.
                request.language = s->request.language;
                request.threads = s->request.threads;
                request.vad.speechPadMs = s->request.vad.speechPadMs;
            }
        }
        auto tap = std::make_shared<AudioTap>(); const auto id = ++s->current;
        s->currentObs = s->useObs;
        if (s->currentObs && (s->mode != "live" || request.language != "zh")) request.stream.reset();
        if (request.stream && s->engineRequestProvider
            && !s->engineRequestProvider(QString::fromStdString(request.stream->modelId))) {
            request.stream.reset();
            s->serviceStreamReason[id] = "stale";
            qInfo() << "[SubDiag:stream] fallback utcMs=" << QDateTime::currentMSecsSinceEpoch()
                    << "job=" << id << "reason=stale";
        }
        // Drafts come from the final model re-reading the open sentence: as accurate as the finals,
        // nothing extra to load.
        if (s->currentObs && s->mode == "live"
            && settings()->value("asr/draft", "rolling").toString() == "rolling") {
            request.stream.emplace();
            request.stream->engineId = request.engineId;
            request.stream->modelId = request.modelId;
            request.stream->kind = "rolling";
        }
        s->video = QString::fromStdString(path.u8string()); s->videos[id] = s->video;
        s->recording = true; s->state = "live"; s->level = !s->currentObs && s->mode == "after" ? 3 : 0;
        s->diagnostic = std::make_shared<IngestDiagnostics>();
        setProperty("subrecDeliveredSplices", QVariant::fromValue<qulonglong>(0));
        s->progress = s->lag = 0; s->error.clear(); s->lastSrt.clear(); s->reason.clear();
        auto w = s->worker; auto video = s->video; auto live = s->live; const bool realtime = s->mode == "live";
        if (s->currentObs) {
            s->clearCurrentLine();
            s->obsDiagnostic = {};
            QMetaObject::invokeMethod(w, [w, s, id, video, tap, request, live, realtime, config = s->obs, glossary = s->glossary] {
                w->beginObs(s, id, video, tap, request, live, config, realtime, glossary);
            }, Qt::QueuedConnection);
        } else {
            s->pendingConfirmed.clear(); s->pendingTentative.clear();
            auto diagnostic = s->diagnostic;
            QMetaObject::invokeMethod(s->runner, [w, id, video, tap, request, live, realtime, diagnostic] { w->begin(id, video, tap, request, live, realtime, diagnostic); }, Qt::QueuedConnection);
        }
        emit changed(); return tap;
    } catch (...) { return {}; }
}
void SubtitleService::endRecording(bool finalized) noexcept {
    try {
        auto s = stateOf(this);
        FinishTrace trace(s->current, "SubtitleService endRecording");
        finishLog(s->current, "endRecording request") << "finalized=" << finalized << "recording=" << s->recording << "closing=" << s->closing;
        if (!s->recording || s->closing) return;
        s->recording = false;
        if (!s->currentObs || s->level != 4) s->state = finalized ? "finishing" : "idle";
        if (s->currentObs) {
            s->clearCurrentLine();
            if (s->level != 4) s->reason.clear();
        }
        auto w = s->worker; auto id = s->current;
        QMetaObject::invokeMethod(s->runner, [w, id, finalized] { w->end(id, finalized); }, Qt::QueuedConnection); emit changed();
    } catch (...) {}
}
void SubtitleService::onRecorderHealth(const subtitle::RecorderHealth &health) {
    auto s = stateOf(this); if (s->closing || s->currentObs) return;
    auto runner = s->runner;
    QMetaObject::invokeMethod(runner, [runner, health] { runner->onHealthSample(health); }, Qt::QueuedConnection);
}
void SubtitleService::onRecorderHealth(const subtitle::RecorderHealth &health, const subtitle::RecordingEvidence &evidence) {
    auto s = stateOf(this); if (s->closing || s->currentObs) return;
    auto runner = s->runner;
    QMetaObject::invokeMethod(runner, [runner, health, evidence] { runner->onHealthSample(health, evidence); }, Qt::QueuedConnection);
}
void SubtitleService::setEngineRequestProvider(EngineRequestProvider provider) {
    auto s = stateOf(this); if (s->closing) return;
    s->engineRequestProvider = std::move(provider);
}
void SubtitleService::setBackendFactory(subtitle::AsrBackendFactory *factory) {
    auto s = stateOf(this); if (s->closing) return;
    s->obs.factory = factory;
    reloadSettings();
}
bool SubtitleService::available() const { return stateOf(this)->available; }
QString SubtitleService::state() const { return stateOf(this)->state; }
qreal SubtitleService::progress() const { return stateOf(this)->progress; }
qreal SubtitleService::lagSeconds() const { return stateOf(this)->lag; }
QString SubtitleService::lastSrtPath() const { return stateOf(this)->lastSrt; }
QString SubtitleService::lastError() const { return stateOf(this)->error; }
QString SubtitleService::currentJobVideoPath() const { return stateOf(this)->video; }
QString SubtitleService::currentLine() const { return currentConfirmed() + currentTentative(); }
QString SubtitleService::currentConfirmed() const { return stateOf(this)->confirmed; }
QString SubtitleService::currentTentative() const { return stateOf(this)->tentative; }
int SubtitleService::degradeLevel() const { return stateOf(this)->level; }
QString SubtitleService::degradeReason() const { return stateOf(this)->reason; }
QString SubtitleService::refineState() const { return {}; }
qreal SubtitleService::refineProgress() const { return 0; }
QVariantList SubtitleService::wordPacks() const { return stateOf(this)->packs.list(); }
void SubtitleService::refreshWordPacks() { stateOf(this)->packs.reload(); }
QString SubtitleService::createWordPackFolder() {
    auto s = stateOf(this);
    return s->packs.createFolder() ? s->packs.folder() : QString{};
}
void SubtitleService::setWordPackEnabled(const QString &id, bool enabled) {
    auto cfg = settings();
    auto ids = cfg->value("asr/wordPacks").toStringList();
    ids.removeIf([&](const QString &known) { return !known.compare(id, Qt::CaseInsensitive); });
    if (enabled) ids << id;
    cfg->setValue("asr/wordPacks", ids);
    stateOf(this)->packs.setEnabled(ids);
}
void SubtitleService::openLastSrtFolder() {
    const auto folder = QFileInfo(lastSrtPath()).absolutePath(); if (lastSrtPath().isEmpty()) return;
#ifdef Q_OS_WIN
    QProcess::startDetached("explorer.exe", {QDir::toNativeSeparators(folder)});
#elif defined(Q_OS_MACOS)
    QProcess::startDetached("open", {folder});
#else
    QProcess::startDetached("xdg-open", {folder});
#endif
}
bool SubtitleService::regenerate(const QString &) { return false; } // M3
void SubtitleService::cancelRefine() {} // M2
void SubtitleService::cancelCurrent() {
    auto s = stateOf(this); if (s->closing) return;
    if (s->currentObs) {
        s->recording = false;
        s->clearCurrentLine();
    }
    auto w = s->worker; auto id = s->current;
    QMetaObject::invokeMethod(w, [w, id] { w->cancel(id); }, Qt::QueuedConnection);
}
void SubtitleService::restoreLive() { auto s = stateOf(this); if (s->closing || s->currentObs) return; auto r = s->runner; auto id = s->current; QMetaObject::invokeMethod(r, [r, id] { r->restoreLive(id); }, Qt::QueuedConnection); }
void SubtitleService::shutdown(int timeoutMs) {
    auto s = stateOf(this); if (s->closing) return;
    if (!s->currentObs && s->current && s->serviceStreamReason[s->current].empty()) {
        auto r = detail::runnerStreamFallbackReason(s->runner, s->current);
        if (!r.empty()) s->serviceStreamReason[s->current] = std::move(r);
    }
    s->recording = false;
    s->lineTimer.stop();
    s->clearCurrentLine();
    s->closing = true;
    auto w = s->worker; auto t = &s->thread;
    QMetaObject::invokeMethod(s->runner, [w, t, timeoutMs] { w->shutdown(std::max(0, timeoutMs)); t->quit(); }, Qt::QueuedConnection);
}

subtitle::ServiceDiagnostics subtitle::serviceDiagnostics(const SubtitleService *service)
{
    const auto s = stateOf(service);
    if (s->currentObs) {
        auto result = s->obsDiagnostic;
        if (auto it = s->serviceStreamReason.find(s->current); it != s->serviceStreamReason.end()) result.streamFallbackReason = it->second;
        return result;
    }
    ServiceDiagnostics result;
    result.committed16k = s->diagnostic->committed.load(std::memory_order_relaxed);
    result.written16k = s->diagnostic->written.load(std::memory_order_relaxed);
    result.sampledUtcMs = s->diagnostic->sampledUtcMs.load(std::memory_order_relaxed);
    if (s->runnerDiagnostic->job.load(std::memory_order_acquire) == s->current) {
        const auto &r = *s->runnerDiagnostic;
        result.lastProgressUtcMs = r.lastProgressUtcMs.load(std::memory_order_relaxed);
        result.streamN = r.streamN.load(std::memory_order_relaxed);
        result.streamLagMaxSec = r.streamLagMaxSec.load(std::memory_order_relaxed);
        result.streamRevisions = r.streamRevisions.load(std::memory_order_relaxed);
        result.streamKills = r.streamKills.load(std::memory_order_relaxed);
    }
    if (auto it = s->serviceStreamReason.find(s->current); it != s->serviceStreamReason.end() && !it->second.empty()) {
        result.streamFallbackReason = it->second;
    } else if (!s->closing && s->current != 0) {
        result.streamFallbackReason = detail::runnerStreamFallbackReason(s->runner, s->current);
    }
    return result;
}
