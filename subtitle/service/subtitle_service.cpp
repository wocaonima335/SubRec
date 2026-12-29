// 界面线程：读设置、选管线、把当前录制的状态交给界面。怎样识别和存盘由管线负责（subtitle_pipeline.h）。
#include "subtitle/service/subtitle_service.h"
#include "subtitle/core/diagnostic_log.h"
#include "subtitle/service/subtitle_metatypes.h"
#include "subtitle/service/obs_pipeline.h"
#include "subtitle/service/pipeline_support.h"
#include "subtitle/service/subtitle_diagnostics.h"
#include "subtitle/service/subtitle_pipeline.h"
#include "subtitle/service/word_packs.h"
#if SUBREC_LEGACY_SUBTITLE
#include "subtitle/legacy/legacy_pipeline.h"
#endif
#include "subtitle/tap/audio_tap.h"
#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QProcess>
#include <QSettings>
#include <QSignalBlocker>
#include <QStandardPaths>
#include <QThread>
#include <QTimer>
#include <QVariant>
#include <algorithm>
#include <iterator>
#include <map>

namespace {
using namespace subtitle;
using detail::finishLog;
using detail::FinishTrace;
using detail::subtitleSettings;

QString wordPackFolder() {
    const auto chosen = subtitleSettings()->value("asr/wordPackDir").toString();
    return chosen.isEmpty() ? QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + "/wordlists" : chosen;
}
struct ServiceState final : QObject, SubtitleStatus {
    explicit ServiceState(SubtitleService *q) : QObject(q), q(q), onThread(new QObject), lineTimer(this) {
        qRegisterSubtitleMetaTypes();
        diagnostic::sink.store(+[](const char *line) { qInfo().noquote() << line; }, std::memory_order_release);
        thread.setObjectName("subtitle");
        onThread->moveToThread(&thread);
        connect(&thread, &QThread::finished, onThread, &QObject::deleteLater);
        lineTimer.setTimerType(Qt::PreciseTimer); lineTimer.setInterval(250);
        connect(&lineTimer, &QTimer::timeout, this, [this] { publishPendingLine(); });
        QObject::connect(&packs, &WordPacks::changed, this, [this] {
            applyGlossary();
            emit this->q->wordPacksChanged();
        });
        lineTimer.start(); thread.start();
    }
    ~ServiceState() override {
        if (thread.isRunning()) {
            if (!closing) finishPipelines(3000);
            thread.wait(); // teardown only; endRecording/shutdown never wait on the GUI thread
        }
    }
    // The one place that knows which pipelines there are. Each is created when it is first chosen.
    SubtitlePipeline &pipeline(const QString &name) {
        if (name == "legacy") {
#if SUBREC_LEGACY_SUBTITLE
            if (!legacy) legacy = createLegacyPipeline(*this, thread);
            return *legacy;
#else
            qWarning() << "[SubDiag:service] asr/pipeline=legacy is not in this build, using obs";
#endif
        }
        if (!obs) obs = createObsPipeline(*this, thread);
        return *obs;
    }
    std::vector<SubtitlePipeline *> pipelines() const {
        std::vector<SubtitlePipeline *> created;
        for (const auto *slot : {&obs, &legacy}) if (*slot) created.push_back(slot->get());
        return created;
    }
    void finishPipelines(int timeoutMs) {
        QMetaObject::invokeMethod(onThread, [all = pipelines(), t = &thread, timeoutMs] {
            QElapsedTimer elapsed; elapsed.start();
            for (auto *each : all) each->finish(std::max(0, timeoutMs - int(elapsed.elapsed())));
            t->quit();
        }, Qt::QueuedConnection);
    }
    void applyGlossary() {
        glossary = parseGlossary(subtitleSettings()->value("asr/glossary").toString().toStdString());
        for (auto &entry : glossary) entry.priority = 1;
        auto more = packs.entries();
        glossary.insert(glossary.end(), std::make_move_iterator(more.begin()), std::make_move_iterator(more.end()));
        if (recording) active->setGlossary(glossary);
    }
    void publishPendingLine() {
        if (confirmed == pendingConfirmed && tentative == pendingTentative) return;
        confirmed = pendingConfirmed; tentative = pendingTentative;
        linePublished.start();
        emit q->currentLineChanged();
    }

    // ---- SubtitleStatus ----
    void changed() override { emit q->changed(); }
    void jobProgress(JobId id, const QString &name, int percent) override { emit q->jobProgress(videos[id], name, percent); }
    void showLine(const QString &solid, const QString &draft) override {
        queueLine(solid, draft);
        // Still at most 4 Hz, but the first change after a quiet interval shows at once.
        if (!linePublished.isValid() || linePublished.elapsed() >= lineTimer.interval()) publishPendingLine();
    }
    void queueLine(const QString &solid, const QString &draft) override { pendingConfirmed = solid; pendingTentative = draft; }
    void clearLine() override {
        pendingConfirmed.clear(); pendingTentative.clear();
        if (confirmed.isEmpty() && tentative.isEmpty()) return;
        confirmed.clear(); tentative.clear();
        emit q->currentLineChanged();
    }
    void setDeliveredSplices(uint64_t count) override { q->setProperty("subrecDeliveredSplices", QVariant::fromValue<qulonglong>(count)); }

    SubtitleService *q;
    QThread thread;    // everything the pipelines run off the GUI thread, except recognition
    QObject *onThread; // lives there, for messages that are not one pipeline's own
    std::unique_ptr<SubtitlePipeline> obs, legacy;
    SubtitlePipeline *chosen = nullptr; // by the settings, for the next recording
    SubtitlePipeline *active = nullptr; // of the current (or last) recording
    AsrBackendFactory *backends = nullptr;
    QTimer lineTimer;
    QElapsedTimer linePublished;
    std::map<JobId, QString> videos;
    bool closing = false;
    QString mode = "off", video, confirmed, tentative, pendingConfirmed, pendingTentative;
    EngineRequest request; LiveConfig live;
    std::vector<GlossaryEntry> glossary; // the user's own words first, then the enabled word packs
    WordPacks packs{wordPackFolder()};
    SubtitleService::EngineRequestProvider engineRequestProvider;
};
ServiceState *stateOf(const SubtitleService *q) { for (auto c : q->children()) if (auto s = dynamic_cast<ServiceState *>(c)) return s; Q_UNREACHABLE(); }
}
SubtitleService::SubtitleService(QObject *parent) : QObject(parent) { new ServiceState(this); reloadSettings(); }
SubtitleService::~SubtitleService() { delete stateOf(this); }
void SubtitleService::reloadSettings() {
    auto s = stateOf(this); if (s->closing) return;
    auto cfg = subtitleSettings(); s->mode = cfg->value("asr/mode", "off").toString();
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
    const bool injectedHostOnly = !s->backends && (!detail::testHook("SUBREC_TEST_ASR_EXE").isEmpty() || !detail::testHook("SUBREC_TEST_ASR_FAKE").isEmpty());
    s->chosen = &s->pipeline(cfg->value("asr/pipeline", injectedHostOnly ? "legacy" : "obs").toString());
    for (auto *each : s->pipelines()) each->reload({*cfg, s->live, s->backends});
    s->available = s->chosen->available();
    if (!s->recording && s->state != "finishing") s->state = s->chosen->restingState(s->mode == "off");
    emit changed();
}
std::shared_ptr<AudioTap> SubtitleService::beginRecording(const std::filesystem::path &path) noexcept {
    try {
        auto s = stateOf(this); if (s->closing || s->mode == "off" || !s->available || s->recording) return {};
        s->packs.reload(); // files that changed while nothing was watching
        PipelineJob job;
        job.request = s->request;
        if (s->engineRequestProvider) {
            if (auto provided = s->engineRequestProvider(QString::fromStdString(s->request.modelId));
                provided && !provided->engineId.empty()) {
                job.request = std::move(*provided);
                // ModelManager resolves the installed model; these existing user
                // settings remain owned by Service. Keep other provider fields.
                job.request.language = s->request.language;
                job.request.threads = s->request.threads;
                job.request.vad.speechPadMs = s->request.vad.speechPadMs;
            }
            job.installed = [s](const std::string &modelId) { return s->engineRequestProvider(QString::fromStdString(modelId)).has_value(); };
        }
        auto tap = std::make_shared<AudioTap>(); const auto id = ++s->current;
        const auto video = QString::fromStdString(path.u8string());
        job.id = id; job.video = video; job.tap = tap;
        job.live = s->live; job.mode = s->mode; job.glossary = s->glossary;
        s->level = 0;
        s->active = s->chosen;
        s->active->start(std::move(job));
        s->video = video; s->videos[id] = video;
        s->recording = true; s->state = "live";
        s->setDeliveredSplices(0);
        s->progress = s->lag = 0; s->error.clear(); s->lastSrt.clear(); s->reason.clear();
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
        s->active->stop(s->current, finalized);
        emit changed();
    } catch (...) {}
}
void SubtitleService::onRecorderHealth(const subtitle::RecorderHealth &health) {
    auto s = stateOf(this); if (s->closing) return;
    (s->active ? s->active : s->chosen)->onRecorderHealth(health, nullptr);
}
void SubtitleService::onRecorderHealth(const subtitle::RecorderHealth &health, const subtitle::RecordingEvidence &evidence) {
    auto s = stateOf(this); if (s->closing) return;
    (s->active ? s->active : s->chosen)->onRecorderHealth(health, &evidence);
}
void SubtitleService::setEngineRequestProvider(EngineRequestProvider provider) {
    auto s = stateOf(this); if (s->closing) return;
    s->engineRequestProvider = std::move(provider);
}
void SubtitleService::setBackendFactory(subtitle::AsrBackendFactory *factory) {
    auto s = stateOf(this); if (s->closing) return;
    s->backends = factory;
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
    auto cfg = subtitleSettings();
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
    auto s = stateOf(this); if (s->closing || !s->active) return;
    s->active->cancel(s->current);
}
void SubtitleService::restoreLive() {
    auto s = stateOf(this); if (s->closing || !s->active) return;
    s->active->restoreLive(s->current);
}
void SubtitleService::shutdown(int timeoutMs) {
    auto s = stateOf(this); if (s->closing) return;
    if (s->active) s->active->prepareShutdown();
    s->recording = false;
    s->lineTimer.stop();
    s->clearLine();
    s->closing = true;
    s->finishPipelines(std::max(0, timeoutMs));
}

subtitle::ServiceDiagnostics subtitle::serviceDiagnostics(const SubtitleService *service)
{
    const auto *active = stateOf(service)->active;
    return active ? active->diagnostics() : ServiceDiagnostics{};
}
