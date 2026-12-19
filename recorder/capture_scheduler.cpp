#include "capture_scheduler.h"

#include "capture/ddagrab_capture_backend.h"
#include "capture/ddagrab_screen_source.h"
#include "capture/dshow_capture_backend.h"
#ifdef _WIN32
#include "capture/wasapi_capture_backend.h"
#endif
#include "recorder/ffrecorder.h"
#if defined(SUBREC_HAS_SUBTITLE)
#include "thread/ffaencoderthread.h"
#endif

extern "C" {
#include <libavutil/time.h>
}

#include <QDebug>
#include <QDir>
#include <QMetaObject>
#include <QSettings>
#include <QThread>

#include <algorithm>
#if defined(SUBREC_HAS_SUBTITLE)
#include "subtitle/tap/audio_tap.h"

void CaptureScheduler::setRecordingAudioHook(subtitle::RecordingAudioHook *hook)
{
    if (!onControlThread("setRecordingAudioHook")) return;
    // Do not replace a hook while a producer or a retained session can use it.
    if (m_session || m_subtitleRecording) return;
    m_audioHook = hook;
}

bool CaptureScheduler::subtitleFloatingLineSafe() const
{
    if (!onControlThread("subtitleFloatingLineSafe")) return false;
    if (m_state != CaptureSchedulerState::Running || !m_session) return false;
    const auto &config = m_session->config();
    // No public active-backend query exists after a fallback. Be conservative.
    return config.videoInput.backend == CaptureBackend::DesktopDuplication
        && !config.videoFallbackInput;
}

uint64_t CaptureScheduler::subtitleDroppedBlocks() const
{
    return m_recordingTap ? m_recordingTap->stats().droppedBlocks : m_subtitleDroppedBlocks;
}

uint64_t CaptureScheduler::subtitleSplices() const
{
    return m_recordingTap ? m_recordingTap->stats().splices : m_subtitleSplices;
}

void CaptureScheduler::endSubtitleRecording(bool finalized)
{
    if (!m_subtitleRecording) return;
    m_subtitleRecording = false;
    // A failed opener may still be unwinding. Abort is safe from any thread;
    // it prevents its remaining pushes from entering a finished subtitle job.
    if (!finalized && m_recordingTap) m_recordingTap->abort();
    m_audioHook->endRecording(finalized);
    if (m_recordingTap) {
        const auto stats = m_recordingTap->stats();
        m_subtitleDroppedBlocks = stats.droppedBlocks;
        m_subtitleSplices = stats.splices;
        qInfo() << "[SubtitleTap] dropped=" << stats.droppedBlocks
                << "maxPushNs=" << stats.maxPushNs << "splices=" << stats.splices;
    }
    m_recordingTap.reset();
}
#endif

QString captureSchedulerStateName(CaptureSchedulerState state)
{
    switch (state) {
    case CaptureSchedulerState::Idle: return QStringLiteral("Idle");
    case CaptureSchedulerState::Preparing: return QStringLiteral("Preparing");
    case CaptureSchedulerState::Running: return QStringLiteral("Running");
    case CaptureSchedulerState::Paused: return QStringLiteral("Paused");
    case CaptureSchedulerState::Stopping: return QStringLiteral("Stopping");
    case CaptureSchedulerState::Failed: return QStringLiteral("Failed");
    }
    return QStringLiteral("Unknown");
}

namespace {
const char *const kScreenBackendKey = "capture/screenBackend";
// HKCU\Software\SubRec\SubRec on Windows.
const char *const kSettingsOrganization = "SubRec";
const char *const kSettingsApplication = "SubRec";
} // namespace

CaptureScheduler::CaptureScheduler(FFRecorder &recorder)
    : QObject(nullptr), m_recorder(recorder)
{
    const QString audioBackend = qEnvironmentVariable("SUBREC_SYSTEM_AUDIO_BACKEND").trimmed().toLower();
    if (audioBackend == "dshow") m_systemAudioBackendPreference = SystemAudioBackendPreference::DirectShow;
    else if (audioBackend == "wasapi") m_systemAudioBackendPreference = SystemAudioBackendPreference::Wasapi;
    else if (!audioBackend.isEmpty() && audioBackend != "auto")
        qWarning() << "[CaptureScheduler] invalid SUBREC_SYSTEM_AUDIO_BACKEND; using auto:" << audioBackend;
    const QString fromEnv = qEnvironmentVariable("SUBREC_CAPTURE_BACKEND");
    if (!fromEnv.trimmed().isEmpty()) {
        if (const auto parsed = parseScreenBackendPreference(fromEnv)) {
            m_screenBackendPreference = *parsed;
            m_screenBackendFromEnv = true;
        } else {
            qWarning() << "[CaptureScheduler] ignoring SUBREC_CAPTURE_BACKEND=" << fromEnv
                       << "(expected auto, ddagrab or dshow)";
        }
    }
    if (!m_screenBackendFromEnv) {
        QSettings settings(QString::fromLatin1(kSettingsOrganization),
                           QString::fromLatin1(kSettingsApplication));
        const QString saved = settings.value(kScreenBackendKey).toString();
        if (const auto parsed = parseScreenBackendPreference(saved)) {
            m_screenBackendPreference = *parsed;
        }
    }
    qInfo() << "[CaptureScheduler] screen backend preference"
            << screenBackendPreferenceName(m_screenBackendPreference)
            << (m_screenBackendFromEnv ? "(SUBREC_CAPTURE_BACKEND)" : "(settings)");
}

CaptureScheduler::~CaptureScheduler()
{
    stop();
}

void CaptureScheduler::initialize()
{
    if (!onControlThread("initialize")) return;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_recorder.initialize();
    }
    refreshDevices();
    qDebug() << "[CaptureScheduler] initialize finished";
}

bool CaptureScheduler::onControlThread(const char *operation) const
{
    if (QThread::currentThread() == thread()) return true;
    qWarning() << "[CaptureScheduler] rejected off-thread control operation" << operation;
    return false;
}

bool CaptureScheduler::start()
{
    if (!onControlThread("start")) return false;
    std::unique_ptr<CaptureSession> previous;
    std::uint64_t sessionId;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_state != CaptureSchedulerState::Idle && m_state != CaptureSchedulerState::Failed) {
            qDebug() << "[CaptureScheduler] start ignored in state" << captureSchedulerStateName(m_state);
            return false;
        }
        sessionId = ++m_sessionId;
        setStateLocked(CaptureSchedulerState::Preparing, QStringLiteral("start requested"));
        previous = std::move(m_session);
    }
    // A failed previous opener may still be returning after posting its result.
    // Never join it while holding the state mutex, and never reuse its session.
    if (previous && !previous->release()) {
#if defined(SUBREC_HAS_SUBTITLE)
        endSubtitleRecording(false);
#endif
        std::lock_guard<std::mutex> lock(m_mutex);
        m_session = std::move(previous);
        failLocked(QStringLiteral("Previous capture worker is still stopping; retry Stop before recording again."));
        return false;
    }

#if defined(SUBREC_HAS_SUBTITLE)
    endSubtitleRecording(false); // any failed previous job, outside m_mutex
#endif
    CaptureConfig config;
    const CaptureStartResult configResult =
        m_testConfigHook ? m_testConfigHook(&config) : buildCurrentConfig(&config);
    if (!configResult.ok) {
        onSessionStarted(sessionId, configResult);
        return false;
    }

#if defined(SUBREC_HAS_SUBTITLE)
    m_subtitleDroppedBlocks = 0;
    m_subtitleSplices = 0;
    if (m_audioHook && config.audioEnabled) {
        const auto path = QDir(config.outputPath).filePath(config.outputFileName);
        m_recordingTap = m_audioHook->beginRecording(std::filesystem::u8path(path.toUtf8().toStdString()));
        m_subtitleRecording = true;
    }
#endif
    auto next = std::make_unique<CaptureSession>(m_recorder);
#if defined(SUBREC_HAS_SUBTITLE)
    next->setAudioTap(m_recordingTap);
#endif
    next->testOpenerOverride = m_testOpenerHook;
    if (!next->create()) {
        CaptureError error;
        error.stage = CaptureErrorStage::Configuration;
        error.userMessage = QStringLiteral("Unable to initialize the capture session.");
        error.remediation = QStringLiteral("Restart the application.");
        onSessionStarted(sessionId, CaptureStartResult::failure(std::move(error)));
        return false;
    }
    auto *session = next.get();
    // Reset fatal diagnostics for the next accepted recording before it can
    // publish Running. This also avoids a stale queued clear erasing a new
    // session's first error.
    m_recorder.clearCaptureError();
    // Flush any worker error notifications that were queued before this new
    // start, while keeping the clear ahead of notifications from this run.
    QMetaObject::invokeMethod(&m_recorder, "clearCaptureError", Qt::QueuedConnection);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_session = std::move(next);
    }
    if (!session->start(config, [this, sessionId](const CaptureStartResult &result) {
            // The scheduler outlives the opener: its destructor joins the session.
            // QObject removes queued calls on destruction. No worker takes m_mutex.
            QMetaObject::invokeMethod(this, [this, sessionId, result]() {
                onSessionStarted(sessionId, result);
            }, Qt::QueuedConnection);
        })) {
        CaptureError error;
        error.stage = CaptureErrorStage::ThreadStart;
        error.userMessage = QStringLiteral("Unable to launch the capture session.");
        error.remediation = QStringLiteral("Retry after refreshing devices.");
        onSessionStarted(sessionId, CaptureStartResult::failure(std::move(error)));
        return false;
    }
    return true;
}

void CaptureScheduler::stop()
{
    if (!onControlThread("stop")) return;
    std::unique_ptr<CaptureSession> stopping;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        ++m_sessionId; // Invalidate already posted startup results, including failures.
        if (!m_session) {
            setStateLocked(CaptureSchedulerState::Idle, QStringLiteral("stop without session"));
            return;
        }
        setStateLocked(CaptureSchedulerState::Stopping, QStringLiteral("stop requested"));
        stopping = std::move(m_session);
    }
    // Unique ownership remains here until opener + cleanup have completed.
    // stop is intentionally synchronous for aboutToQuit; requestStop is not.
    stopping->requestStop();
    if (!stopping->release()) {
#if defined(SUBREC_HAS_SUBTITLE)
        endSubtitleRecording(false);
#endif
        std::lock_guard<std::mutex> lock(m_mutex);
        m_session = std::move(stopping); // Keep all borrowed contexts owned; no detach/UAF.
        failLocked(QStringLiteral("Capture worker did not stop before the deadline; resources retained. Retry Stop."));
        return;
    }
#if defined(SUBREC_HAS_SUBTITLE)
    endSubtitleRecording(stopping->mp4Finalized() && m_recorder.captureError().isEmpty());
#endif
    stopping.reset();
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        setStateLocked(CaptureSchedulerState::Idle, QStringLiteral("session released"));
    }
}

void CaptureScheduler::pause()
{
    if (!onControlThread("pause")) return;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_state != CaptureSchedulerState::Running) {
        qDebug() << "[CaptureScheduler] pause ignored in state" << captureSchedulerStateName(m_state);
        return;
    }
    m_recorder.applyPauseState(true, av_gettime_relative());
#if defined(SUBREC_HAS_SUBTITLE)
    const int64_t pts48k = av_rescale(m_recorder.mediaClock().nowMediaUs(), 48000, 1000000);
    if (m_recordingTap) {
        if (auto *worker = m_recorder.getAEncoderThread())
            worker->requestSpliceAt(pts48k, true);
    }
#endif
    setStateLocked(CaptureSchedulerState::Paused, QStringLiteral("pause requested"));
}

void CaptureScheduler::resume()
{
    if (!onControlThread("resume")) return;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_state != CaptureSchedulerState::Paused) {
        qDebug() << "[CaptureScheduler] resume ignored in state" << captureSchedulerStateName(m_state);
        return;
    }
    m_recorder.applyPauseState(false, av_gettime_relative());
#if defined(SUBREC_HAS_SUBTITLE)
    const int64_t pts48k = av_rescale(m_recorder.mediaClock().nowMediaUs(), 48000, 1000000);
    if (m_recordingTap) {
        if (auto *worker = m_recorder.getAEncoderThread())
            worker->requestSpliceAt(pts48k, false);
    }
#endif
    setStateLocked(CaptureSchedulerState::Running, QStringLiteral("resume requested"));
}

bool CaptureScheduler::changeVideoSource(bool useScreen)
{
    if (!onControlThread("changeVideoSource")) return false;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!configurationMutableLocked()) {
        qDebug() << "[CaptureScheduler] video source change ignored while capture is active";
        return false;
    }
    m_useScreen = useScreen;
    m_selectedVideoDeviceId.clear();
    // Pick the first device of the new kind now; before, the id stayed empty until the next
    // refreshDevices() and a start in between failed with "No ... device is selected".
    selectDefaultDevicesLocked();
    qDebug() << "[CaptureScheduler] video source set to" << (useScreen ? "screen" : "camera");
    QMetaObject::invokeMethod(&m_recorder, "notifyDeviceConfigurationChanged", Qt::QueuedConnection);
    return true;
}

bool CaptureScheduler::changeAudioSource(bool useSystemAudio)
{
    return setAudioMode(useSystemAudio ? QStringLiteral("system") : QStringLiteral("microphone"));
}

void CaptureScheduler::notifyAudioConfigurationLocked()
{
    QMetaObject::invokeMethod(&m_recorder, "notifyAudioSourceChanged", Qt::QueuedConnection);
    QMetaObject::invokeMethod(&m_recorder, "notifyDeviceConfigurationChanged", Qt::QueuedConnection);
}

QString CaptureScheduler::microphoneIdLocked(const QString &requested) const
{
    const QString wanted = requested.isEmpty() ? m_selectedMicrophoneId : requested;
    const auto valid = [](const CaptureDevice &d) {
        return d.kind == CaptureDeviceKind::Microphone && d.available
            && d.backend == CaptureBackend::DirectShow;
    };
    for (const auto &d : m_devices) if (valid(d) && d.id == wanted) return d.id;
    if (!requested.isEmpty()) return {}; // Explicit invalid IDs never silently select another mic.
    for (const auto &d : m_devices) if (valid(d)) return d.id;
    return {};
}

bool CaptureScheduler::setAudioMode(const QString &mode)
{
    if (!onControlThread("setAudioMode")) return false;
    const QString normalized = mode.trimmed().toLower();
    if (normalized == QLatin1String("both")) return setMixMicrophone({});
    if (normalized != QLatin1String("system") && normalized != QLatin1String("microphone")
        && normalized != QLatin1String("none")) return false;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!configurationMutableLocked()) return false;
    m_audioEnabled = normalized != QLatin1String("none");
    m_useSystemAudio = normalized != QLatin1String("microphone");
    m_mixMicrophoneId.clear();
    m_selectedAudioDeviceId = m_useSystemAudio ? m_selectedSystemAudioId : microphoneIdLocked();
    selectDefaultDevicesLocked();
    notifyAudioConfigurationLocked();
    return true;
}

bool CaptureScheduler::setMixMicrophone(const QString &deviceId)
{
    if (!onControlThread("setMixMicrophone")) return false;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!configurationMutableLocked() || !audioMixingAvailableLocked()) return false;
    const QString microphone = microphoneIdLocked(deviceId);
    if (microphone.isEmpty()) return false;
    m_audioEnabled = true;
    m_useSystemAudio = true;
    m_selectedMicrophoneId = m_mixMicrophoneId = microphone;
    m_selectedAudioDeviceId = m_selectedSystemAudioId;
    selectDefaultDevicesLocked();
    notifyAudioConfigurationLocked();
    return true;
}

bool CaptureScheduler::clearMix()
{
    if (!onControlThread("clearMix")) return false;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!configurationMutableLocked()) return false;
    m_mixMicrophoneId.clear(); // A single-source or none selection is unchanged.
    notifyAudioConfigurationLocked();
    return true;
}

bool CaptureScheduler::selectMicrophoneDevice(const QString &deviceId)
{
    if (!onControlThread("selectMicrophoneDevice")) return false;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!configurationMutableLocked() || deviceId.isEmpty() || microphoneIdLocked(deviceId).isEmpty()) return false;
    m_selectedMicrophoneId = deviceId;
    if (!m_mixMicrophoneId.isEmpty()) m_mixMicrophoneId = deviceId;
    if (!m_useSystemAudio) m_selectedAudioDeviceId = deviceId;
    notifyAudioConfigurationLocked();
    return true;
}

QString CaptureScheduler::selectedMicrophoneId() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return microphoneIdLocked();
}

void CaptureScheduler::refreshDevices()
{
    if (!onControlThread("refreshDevices")) return;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!configurationMutableLocked()) return;
    }
    m_recorder.clearCaptureError();
    QList<CaptureDevice> devices = DirectShowCaptureBackend().enumerate();
    // Desktop Duplication screens are listed too (marked unavailable without ddagrab).
    devices.append(DdagrabCaptureBackend().enumerate());
#ifdef _WIN32
    devices.append(WasapiCaptureBackend().enumerate());
#endif
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_devices = devices;
        selectDefaultDevicesLocked();
        notifyAudioConfigurationLocked();
    }
    qInfo() << "[CaptureScheduler] device refresh completed count=" << devices.size();
    QMetaObject::invokeMethod(&m_recorder, "notifyDeviceConfigurationChanged", Qt::QueuedConnection);
}

bool CaptureScheduler::selectVideoDevice(const QString &deviceId)
{
    if (!onControlThread("selectVideoDevice")) return false;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!configurationMutableLocked()) return false;
    const CaptureDeviceKind kind = m_useScreen ? CaptureDeviceKind::Screen : CaptureDeviceKind::Camera;
    const auto match = std::find_if(m_devices.cbegin(), m_devices.cend(), [&deviceId, kind](const CaptureDevice &device) {
        return device.id == deviceId && device.kind == kind && device.available;
    });
    if (match == m_devices.cend()) return false;
    m_selectedVideoDeviceId = deviceId;
    QMetaObject::invokeMethod(&m_recorder, "notifyDeviceConfigurationChanged", Qt::QueuedConnection);
    return true;
}

bool CaptureScheduler::selectAudioDevice(const QString &deviceId)
{
    if (!onControlThread("selectAudioDevice")) return false;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!configurationMutableLocked()) return false;
    const CaptureDeviceKind kind = m_useSystemAudio ? CaptureDeviceKind::SystemAudio : CaptureDeviceKind::Microphone;
    const auto match = std::find_if(m_devices.cbegin(), m_devices.cend(), [&deviceId, kind](const CaptureDevice &device) {
        return device.id == deviceId && device.kind == kind && device.available;
    });
    if (match == m_devices.cend()) return false;
    m_selectedAudioDeviceId = deviceId;
    if (!m_useSystemAudio) m_selectedMicrophoneId = deviceId;
    else {
        m_selectedSystemAudioId = deviceId;
        if (match->backend != CaptureBackend::Wasapi) m_mixMicrophoneId.clear();
    }
    notifyAudioConfigurationLocked();
    return true;
}

bool CaptureScheduler::selectMixMicrophone(const QString &deviceId)
{
    return setMixMicrophone(deviceId);
}

CaptureSchedulerState CaptureScheduler::state() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_state;
}

QString CaptureScheduler::lastError() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_lastError;
}

bool CaptureScheduler::useSystemAudio() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_audioEnabled && m_useSystemAudio;
}

QString CaptureScheduler::audioMode() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_audioEnabled) return QStringLiteral("none");
    if (m_useSystemAudio && !m_mixMicrophoneId.isEmpty()) return QStringLiteral("both");
    return m_useSystemAudio ? QStringLiteral("system") : QStringLiteral("microphone");
}

bool CaptureScheduler::mixingEnabled() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_audioEnabled && m_useSystemAudio && !m_mixMicrophoneId.isEmpty();
}

QString CaptureScheduler::mixMicrophoneId() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_mixMicrophoneId;
}

bool CaptureScheduler::audioMixingAvailable() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return audioMixingAvailableLocked();
}

bool CaptureScheduler::audioMixingAvailableLocked() const
{
    if (m_systemAudioBackendPreference == SystemAudioBackendPreference::DirectShow) return false;
    const QString selectedId = m_useSystemAudio ? m_selectedAudioDeviceId : m_selectedSystemAudioId;
    for (const auto &d : m_devices) {
        if (d.id == selectedId && d.kind == CaptureDeviceKind::SystemAudio && d.available)
            return d.backend == CaptureBackend::Wasapi;
    }
    return std::any_of(m_devices.cbegin(), m_devices.cend(), [](const CaptureDevice &d) {
        return d.kind == CaptureDeviceKind::SystemAudio && d.available && d.backend == CaptureBackend::Wasapi;
    });
}

QVariantList CaptureScheduler::devices() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    QVariantList result;
    for (const CaptureDevice &device : m_devices) result.append(device.toVariantMap());
    return result;
}

QString CaptureScheduler::selectedVideoDeviceId() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_selectedVideoDeviceId;
}

QString CaptureScheduler::selectedAudioDeviceId() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_selectedAudioDeviceId;
}

CaptureStartResult CaptureScheduler::buildCurrentConfig(CaptureConfig *config) const
{
    if (!config) {
        CaptureError error;
        error.stage = CaptureErrorStage::Configuration;
        error.userMessage = QStringLiteral("Internal capture configuration target is missing.");
        return CaptureStartResult::failure(std::move(error));
    }

    *config = CaptureConfig{};
    std::optional<QString> dshowScreenId;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        // The selected device decides the video backend ("ddagrab:N" screens use Desktop
        // Duplication; audio likewise follows the selected device backend).
        const auto selectedVideo = std::find_if(m_devices.cbegin(), m_devices.cend(),
                                                [this](const CaptureDevice &device) {
                                                    return device.id == m_selectedVideoDeviceId;
                                                });
        const CaptureBackend videoBackend =
            selectedVideo != m_devices.cend() ? selectedVideo->backend : CaptureBackend::DirectShow;
        config->video = {videoBackend,
                         m_useScreen ? CaptureDeviceKind::Screen : CaptureDeviceKind::Camera,
                         m_selectedVideoDeviceId};
        const auto dshowScreen = std::find_if(m_devices.cbegin(), m_devices.cend(),
                                              [](const CaptureDevice &device) {
                                                  return device.kind == CaptureDeviceKind::Screen
                                                      && device.backend == CaptureBackend::DirectShow
                                                      && device.available;
                                              });
        if (dshowScreen != m_devices.cend()) dshowScreenId = dshowScreen->id;
    }
    const auto videoKind = config->video.kind;
    config->outputPath = m_recorder.outputPath();
    config->outputFileName = m_recorder.outputFileName();

    if (config->outputPath.trimmed().isEmpty() || config->outputFileName.trimmed().isEmpty()) {
        CaptureError error;
        error.stage = CaptureErrorStage::OutputValidation;
        error.userMessage = QStringLiteral("Choose an output folder and filename before recording.");
        error.remediation = QStringLiteral("Set a writable output path and filename in Settings.");
        return CaptureStartResult::failure(std::move(error));
    }
    QDir outputDirectory(config->outputPath);
    if (!outputDirectory.exists() && !QDir().mkpath(config->outputPath)) {
        CaptureError error;
        error.stage = CaptureErrorStage::OutputValidation;
        error.userMessage = QStringLiteral("The output folder cannot be created: %1").arg(config->outputPath);
        error.remediation = QStringLiteral("Choose a writable output folder.");
        return CaptureStartResult::failure(std::move(error));
    }

    DirectShowCaptureBackend dshow;
    CaptureStartResult result = CaptureStartResult::success();
    if (config->video.backend == CaptureBackend::DesktopDuplication) {
        result = DdagrabCaptureBackend().makeInputRequest(videoKind, config->video.deviceId,
                                                          &config->videoInput);
        if (!result.ok) return result;
        // Keep DirectShow screen-capture-recorder as the fallback if ddagrab cannot open.
        if (dshowScreenId) {
            InputRequest fallback;
            if (dshow.makeInputRequest(CaptureDeviceKind::Screen, *dshowScreenId, &fallback).ok)
                config->videoFallbackInput = fallback;
        }
    } else {
        result = dshow.makeInputRequest(videoKind, config->video.deviceId, &config->videoInput);
        if (!result.ok) return result;
    }
    result = buildAudioConfig(config);
    if (!result.ok) return result;
    qInfo() << "[CaptureScheduler] video backend" << captureBackendName(config->videoInput.backend)
            << "device" << config->videoInput.deviceId
            << "fallback" << (config->videoFallbackInput ? config->videoFallbackInput->deviceId : QString())
            << "audio device" << config->audioInput.deviceId;
    return CaptureStartResult::success();
}

CaptureStartResult CaptureScheduler::buildAudioConfig(CaptureConfig *config) const
{
    std::optional<QString> dshowAudioId;
    QString mixMicrophoneId;
    config->audioInput = {};
    config->audioFallbackInput.reset();
    config->microphoneMixInput.reset();
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto selectedAudio = std::find_if(m_devices.cbegin(), m_devices.cend(),
            [this](const CaptureDevice &device) { return device.id == m_selectedAudioDeviceId; });
        mixMicrophoneId = m_mixMicrophoneId;
        config->audio = {selectedAudio != m_devices.cend() ? selectedAudio->backend : CaptureBackend::DirectShow,
                         m_useSystemAudio ? CaptureDeviceKind::SystemAudio : CaptureDeviceKind::Microphone,
                         m_selectedAudioDeviceId};
        config->audioEnabled = m_audioEnabled;
        for (const auto &device : m_devices)
            if (device.kind == CaptureDeviceKind::SystemAudio && device.backend == CaptureBackend::DirectShow && device.available)
                dshowAudioId = device.id;
    }
    if (!config->audioEnabled) return CaptureStartResult::success();
    DirectShowCaptureBackend dshow;
    auto result = CaptureStartResult::success();
    const auto audioKind = config->audio.kind;
#ifdef _WIN32
    if (config->audio.backend == CaptureBackend::Wasapi) {
        result = WasapiCaptureBackend().makeInputRequest(audioKind, config->audio.deviceId, &config->audioInput);
        if (dshowAudioId) {
            InputRequest fallback;
            if (dshow.makeInputRequest(audioKind, *dshowAudioId, &fallback).ok) config->audioFallbackInput = fallback;
        }
    } else
#endif
    result = dshow.makeInputRequest(audioKind, config->audio.deviceId, &config->audioInput);
    if (!result.ok) return result;
    if (!mixMicrophoneId.isEmpty()) {
        if (config->audio.backend != CaptureBackend::Wasapi) {
            CaptureError error;
            error.stage = CaptureErrorStage::Configuration;
            error.userMessage = QStringLiteral("Microphone mixing requires the WASAPI system audio source.");
            return CaptureStartResult::failure(std::move(error));
        }
        InputRequest microphone;
        result = dshow.makeInputRequest(CaptureDeviceKind::Microphone, mixMicrophoneId, &microphone);
        if (!result.ok) return result;
        config->microphoneMixInput = microphone;
        qInfo() << "[CaptureScheduler] mix enabled system=" << config->audioInput.deviceId
                << "microphone=" << microphone.deviceId;
    }
    return result;
}

void CaptureScheduler::selectDefaultDevicesLocked()
{
    const auto selectFirst = [this](CaptureDeviceKind kind, QString &selectedId,
                                    std::optional<CaptureBackend> preferredBackend, bool allowOtherBackend = true) {
        const auto existing = std::find_if(m_devices.cbegin(), m_devices.cend(),
                                           [&selectedId, kind](const CaptureDevice &device) {
                                               return device.id == selectedId && device.kind == kind && device.available;
                                           });
        if (existing != m_devices.cend()) return;
        auto fallback = m_devices.cend();
        if (preferredBackend) {
            fallback = std::find_if(m_devices.cbegin(), m_devices.cend(),
                                    [kind, preferredBackend](const CaptureDevice &device) {
                                        return device.kind == kind && device.available
                                            && device.backend == *preferredBackend;
                                    });
        }
        if (fallback == m_devices.cend() && allowOtherBackend) {
            fallback = std::find_if(m_devices.cbegin(), m_devices.cend(),
                                    [kind](const CaptureDevice &device) {
                                        return device.kind == kind && device.available;
                                    });
        }
        selectedId = fallback == m_devices.cend() ? QString() : fallback->id;
    };
    if (m_useScreen) {
        selectFirst(CaptureDeviceKind::Screen, m_selectedVideoDeviceId, effectiveScreenBackendLocked());
    } else {
        selectFirst(CaptureDeviceKind::Camera, m_selectedVideoDeviceId, std::nullopt);
    }
    selectFirst(m_useSystemAudio ? CaptureDeviceKind::SystemAudio : CaptureDeviceKind::Microphone,
                m_selectedAudioDeviceId,
#ifdef _WIN32
                m_useSystemAudio ? std::optional<CaptureBackend>(
                    m_systemAudioBackendPreference == SystemAudioBackendPreference::DirectShow
                    ? CaptureBackend::DirectShow : CaptureBackend::Wasapi) : std::nullopt,
                !m_useSystemAudio || m_systemAudioBackendPreference != SystemAudioBackendPreference::DirectShow
#else
                std::nullopt
#endif
    );
    if (!m_useSystemAudio) m_selectedMicrophoneId = m_selectedAudioDeviceId;
    else m_selectedSystemAudioId = m_selectedAudioDeviceId;
    m_selectedMicrophoneId = microphoneIdLocked();
    if (!m_mixMicrophoneId.isEmpty()
        && (!audioMixingAvailableLocked() || microphoneIdLocked(m_mixMicrophoneId).isEmpty()))
        m_mixMicrophoneId.clear();
}

CaptureBackend CaptureScheduler::effectiveScreenBackendLocked() const
{
    switch (m_screenBackendPreference) {
    case ScreenBackendPreference::DirectShow:
        return CaptureBackend::DirectShow;
    case ScreenBackendPreference::DesktopDuplication:
        return CaptureBackend::DesktopDuplication;
    case ScreenBackendPreference::Auto:
        break;
    }
    return DdagrabScreenSource::isAvailable() ? CaptureBackend::DesktopDuplication
                                              : CaptureBackend::DirectShow;
}

bool CaptureScheduler::setScreenBackendPreference(ScreenBackendPreference preference)
{
    if (!onControlThread("setScreenBackendPreference")) return false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!configurationMutableLocked()) return false;
        m_screenBackendPreference = preference;
        m_screenBackendFromEnv = false;
        // Re-pick the screen for the new backend (a camera selection is kept).
        if (m_useScreen) {
            m_selectedVideoDeviceId.clear();
            selectDefaultDevicesLocked();
        }
    }
    QSettings settings(QString::fromLatin1(kSettingsOrganization),
                       QString::fromLatin1(kSettingsApplication));
    settings.setValue(kScreenBackendKey, screenBackendPreferenceName(preference));
    qInfo() << "[CaptureScheduler] screen backend preference set to"
            << screenBackendPreferenceName(preference);
    QMetaObject::invokeMethod(&m_recorder, "notifyDeviceConfigurationChanged", Qt::QueuedConnection);
    return true;
}

ScreenBackendPreference CaptureScheduler::screenBackendPreference() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_screenBackendPreference;
}

bool CaptureScheduler::screenBackendFromEnvironment() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_screenBackendFromEnv;
}

bool CaptureScheduler::configurationMutableLocked() const
{
    return m_state == CaptureSchedulerState::Idle || m_state == CaptureSchedulerState::Failed;
}

void CaptureScheduler::onSessionStarted(std::uint64_t sessionId, const CaptureStartResult &result)
{
    std::unique_lock<std::mutex> lock(m_mutex);
    if (sessionId != m_sessionId || m_state != CaptureSchedulerState::Preparing) {
        qDebug() << "[CaptureScheduler] ignored stale startup result session=" << sessionId;
        return;
    }
    if (result.ok) {
        setStateLocked(CaptureSchedulerState::Running, QStringLiteral("session started"));
        return;
    }
    CaptureError error = result.error.value_or(CaptureError{});
    failLocked(error.userMessage.isEmpty() ? QStringLiteral("Capture session failed.") : error.userMessage);
    const QString message = m_lastError;
    lock.unlock();
#if defined(SUBREC_HAS_SUBTITLE)
    endSubtitleRecording(false);
#endif
    m_recorder.setCaptureError(message, error.remediation);
}

void CaptureScheduler::setStateLocked(CaptureSchedulerState newState, const QString &reason)
{
    if (m_state == newState) return;
    qDebug() << "[CaptureScheduler] state" << captureSchedulerStateName(m_state)
             << "->" << captureSchedulerStateName(newState) << reason;
    if (m_state == CaptureSchedulerState::Failed || newState == CaptureSchedulerState::Preparing)
        m_recorder.clearCaptureError(true);
    m_state = newState;
    if (newState != CaptureSchedulerState::Failed) m_lastError.clear();
    QMetaObject::invokeMethod(&m_recorder, "notifyCaptureStateChanged", Qt::QueuedConnection);
}

void CaptureScheduler::failLocked(const QString &message)
{
    m_lastError = message;
    qWarning() << "[CaptureScheduler] failed:" << message;
    setStateLocked(CaptureSchedulerState::Failed, message);
}
