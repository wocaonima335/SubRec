#pragma once
// G: hardware scenario. Included only by the subtitle-enabled application.
#if defined(SUBREC_HAS_SUBTITLE)
#include "capture/autotest_result.h"
#include "capture/autotest_stream_diag.h"
#include "capture/test_hook_gate.h"
#include "recorder/capture_scheduler.h"
#include "recorder/ffrecorder.h"
#include "subtitle/core/subtitle_writers.h"
#include "subtitle/service/subtitle_service.h"
#include "subtitle/service/subtitle_diagnostics.h"
#include "thread/failure_cleanup_deadline.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QPointer>
#include <QTimer>
#include <functional>
#include <memory>

inline void runSubtitleAutoTest(QObject *owner, SubtitleService *service,
                                std::function<void()> start, std::function<void()> stop)
{
    if (!capture::test::hooksEnabled() || !service || !service->available()
        || service->state() == QLatin1String("off")) {
        qWarning() << "[AutoTest] subtitle live requires an installed host/model and asr/mode=live";
        QTimer::singleShot(0, [] { QCoreApplication::exit(AutoTestBadEnvironment); });
        return;
    }
    struct State {
        enum Phase { Starting, Recording, Finishing } phase = Starting;
        QElapsedTimer elapsed;
        bool sawLine = false;
        QElapsedTimer streamElapsed;
        capture::test::StreamDisplayRecorder streamDisplay;
        capture::test::StreamDiagOptions streamOptions = capture::test::streamDiagOptions();
        bool streamReported = false;
    };
    const auto state = std::make_shared<State>();
    state->elapsed.start();
    const int requested = qEnvironmentVariableIntValue("SUBREC_AUTOTEST_RECORD_MS");
    const int recordMs = requested > 0 ? requested : 15000;
    auto *timer = new QTimer(owner);
    timer->setInterval(100);
    // 独立诊断时钟：首次观察到 Running 为零点，收尾时不重置，不改变原有阶段超时。
    const auto observeStream = [state, service = QPointer<SubtitleService>(service)] {
        if (!service || state->streamReported) return;
        if (!state->streamElapsed.isValid()) {
            if (FFRecorder::getInstance().captureScheduler().state() != CaptureSchedulerState::Running) return;
            state->streamElapsed.start();
        }
        state->streamDisplay.observe(service->currentLine(), state->streamElapsed.elapsed());
    };
    QObject::connect(service, &SubtitleService::currentLineChanged, owner, observeStream);
    QObject::connect(&FFRecorder::getInstance(), &FFRecorder::captureStateChanged, owner, observeStream);
    const auto reportStream = [state, service = QPointer<SubtitleService>(service)] {
        if (state->streamReported) return;
        state->streamReported = true;
        state->streamDisplay.finish(state->streamElapsed.isValid() ? state->streamElapsed.elapsed() : 0);
        const auto d = service ? subtitle::serviceDiagnostics(service.data()) : subtitle::ServiceDiagnostics{};
        const capture::test::StreamDiagMetrics metrics{d.streamN, d.streamLagMaxSec, d.streamRevisions,
            QString::fromStdString(d.streamFallbackReason), d.streamKills};
        qInfo().noquote() << QString::fromUtf8(capture::test::streamDiagLog(metrics));
        std::vector<capture::test::StreamFinalCue> finalCues;
        // 仅使用完成状态的最终 SRT，超时或失败时不把旧文件、临时文件当作参照。
        if (service && service->state() == QLatin1String("done")) {
            QFile srt(service->lastSrtPath());
            std::vector<subtitle::Cue> cues;
            if (srt.open(QIODevice::ReadOnly) && subtitle::parseSrt(srt.readAll().toStdString(), cues)) {
                for (const auto &cue : cues)
                    finalCues.push_back({cue.beginMs, cue.endMs, QString::fromStdString(cue.text)});
            }
        }
        std::vector<QJsonObject> rows;
        for (const auto &utt : state->streamDisplay.rows()) {
            rows.push_back(capture::test::streamUttObject(utt, state->streamOptions,
                capture::test::streamMatchFinal(utt, finalCues)));
            qInfo().noquote() << QString::fromUtf8(capture::test::streamUttLog(rows.back()));
        }
        const auto error = capture::test::writeStreamJsonl(state->streamOptions.jsonlPath, rows);
        if (!error.isEmpty()) qWarning() << "[SubDiag:streamExport] error=" << error;
    };
    const auto exitWith = [timer, reportStream](int code) {
        timer->stop();
        reportStream();
        qInfo() << "[AutoTest] record_seconds_subtitle_live result="
                << (code == AutoTestOk ? "PASS" : "FAIL") << "exit code" << code;
        capture_stop::armAutoTestExitWatchdog(code, capture_stop::timeout() + std::chrono::milliseconds(1500));
        QCoreApplication::exit(code);
    };
    const auto logPhase = [state, service = QPointer<SubtitleService>(service)](const char *event) {
        if (!service) return;
        const auto d = subtitle::serviceDiagnostics(service.data());
        qInfo() << "[SubDiag:autotest] utcMs=" << QDateTime::currentMSecsSinceEpoch()
            << "event=" << event << "phase=" << int(state->phase) << "phaseMs=" << state->elapsed.elapsed()
            << "captureState=" << int(FFRecorder::getInstance().captureScheduler().state())
            << "service=" << service->state() << "level=" << service->degradeLevel()
            << "reason=" << service->degradeReason() << "lagSec=" << service->lagSeconds()
            << "committed16k=" << d.committed16k << "written16k=" << d.written16k
            << "sampledUtcMs=" << d.sampledUtcMs << "lastProgressUtcMs=" << d.lastProgressUtcMs
            << "lastError=" << service->lastError();
    };
    logPhase("starting");
    QObject::connect(timer, &QTimer::timeout, owner,
                     [state, service = QPointer<SubtitleService>(service), stop, exitWith, recordMs, logPhase, observeStream] {
        if (!service) { exitWith(AutoTestBadEnvironment); return; }
        auto &recorder = FFRecorder::getInstance();
        const auto captureState = recorder.captureScheduler().state();
        if (!recorder.captureError().isEmpty() || captureState == CaptureSchedulerState::Failed
            || service->state() == QLatin1String("failed") || service->state() == QLatin1String("unavailable")) {
            exitWith(AutoTestCaptureError); return;
        }
        switch (state->phase) {
        case State::Starting:
            if (captureState == CaptureSchedulerState::Running) {
                observeStream();
                state->phase = State::Recording;
                state->elapsed.restart(); logPhase("recording");
            } else if (state->elapsed.elapsed() > 20000) exitWith(AutoTestNotRunning);
            break;
        case State::Recording:
            state->sawLine |= !service->currentLine().isEmpty();
            if (state->elapsed.elapsed() >= recordMs) {
                state->phase = State::Finishing;
                state->elapsed.restart(); logPhase("finishing");
                stop(); // existing shell stop action and its watchdog
            }
            break;
        case State::Finishing:
            if (captureState == CaptureSchedulerState::Idle && service->state() == QLatin1String("done")) {
                logPhase("done");
                QFile srt(service->lastSrtPath());
                std::vector<subtitle::Cue> cues;
                const bool hasCues = srt.open(QIODevice::ReadOnly)
                    && subtitle::parseSrt(srt.readAll().toStdString(), cues) && !cues.empty();
                const QFileInfo video(recorder.outputPath() + "/" + recorder.outputFileName());
                const bool ok = state->sawLine && hasCues && video.exists() && video.size() > 0
                    && recorder.captureScheduler().subtitleDroppedBlocks() == 0;
                qInfo() << "[AutoTest] subtitle currentLine=" << state->sawLine << "cues=" << cues.size()
                        << "dropped=" << recorder.captureScheduler().subtitleDroppedBlocks();
                exitWith(ok ? AutoTestOk : AutoTestNoOutput);
            } else if (state->elapsed.elapsed() > 30000) {
                logPhase("timeout"); exitWith(AutoTestStopTimeout);
            }
            break;
        }
    });
    timer->start();
    QTimer::singleShot(200, owner, std::move(start));
}
#endif
