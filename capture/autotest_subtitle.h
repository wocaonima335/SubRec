#pragma once
#include "subtitle/core/subtitle_writers.h"

#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcessEnvironment>

namespace capture::test {

struct SubtitleAutoTestHistory {
    bool started = false;
    bool recL3 = false;

    void observe(const QString &state, int level, const QString &reason)
    {
        if (state != "off" && state != "idle" && state != "unavailable") started = true;
        if (started && level == 3 && (reason == "rec" || reason == QStringLiteral("优先保证录制流畅")))
            recL3 = true;
    }
};

struct SubtitleOutput {
    QString state;
    QString srtPath;
    quint64 splices;
    bool recL3;
};

inline bool autoTestSubtitleOutputCheck(const SubtitleOutput &output, int expectSplices, QString *why,
                                        const QProcessEnvironment &env = QProcessEnvironment::systemEnvironment())
{
    const QFileInfo info(output.srtPath);
    QFile srt(output.srtPath);
    std::vector<subtitle::Cue> cues;
    const bool parsed = output.state == "done" && info.isFile() && srt.open(QIODevice::ReadOnly)
        && subtitle::parseSrt(srt.readAll().toStdString(), cues);
    const qint64 lastEndMs = parsed && !cues.empty() ? cues.back().endMs : 0;
    const bool part = !output.srtPath.isEmpty() && QFileInfo::exists(output.srtPath + ".part");
    QFile sidecar(info.dir().filePath(info.completeBaseName() + ".subrec.json"));
    QJsonValue flag;
    if (!output.srtPath.isEmpty() && sidecar.open(QIODevice::ReadOnly))
        flag = QJsonDocument::fromJson(sidecar.readAll()).object().value("incomplete");
    const int incomplete = flag.isBool() ? int(flag.toBool()) : -1;

    const auto minEnd = env.value("SUBREC_AUTOTEST_SRT_MIN_END_MS").trimmed();
    const auto expected = env.value("SUBREC_AUTOTEST_EXPECT_SPLICES").trimmed();
    bool validEnd = false, validSplices = false;
    const auto minEndMs = minEnd.toLongLong(&validEnd);
    const auto envSplices = expected.toLongLong(&validSplices);
    QString error;
    if (output.state != "done")
        error = QStringLiteral("Subtitle state is '%1', expected done").arg(output.state);
    else if (!parsed || cues.empty())
        error = QStringLiteral("Missing, empty or invalid SRT: %1").arg(output.srtPath);
    else if (part)
        error = QStringLiteral("Leftover subtitle file: %1.part").arg(output.srtPath);
    else if (incomplete < 0)
        error = QStringLiteral("Missing or invalid sidecar (boolean incomplete required): %1").arg(sidecar.fileName());
    else if (incomplete)
        error = QStringLiteral("Subtitle sidecar has incomplete=true: %1").arg(sidecar.fileName());
    else if (expectSplices > 0 && output.splices != quint64(expectSplices))
        error = QStringLiteral("Expected %1 splices, got %2").arg(expectSplices).arg(output.splices);
    else if (!expected.isEmpty() && (!validSplices || envSplices < 0 || output.splices != quint64(envSplices)))
        error = QStringLiteral("SUBREC_AUTOTEST_EXPECT_SPLICES=%1, got %2 splices").arg(expected).arg(output.splices);
    else if (!minEnd.isEmpty() && (!validEnd || minEndMs < 0 || lastEndMs < minEndMs))
        error = QStringLiteral("SUBREC_AUTOTEST_SRT_MIN_END_MS=%1, last cue ends at %2 ms").arg(minEnd).arg(lastEndMs);
    else if (output.recL3 && env.value("SUBREC_AUTOTEST_FAIL_ON_REC_L3") == "1")
        error = QStringLiteral("Recording entered L3 (rec) with SUBREC_AUTOTEST_FAIL_ON_REC_L3=1");

    qInfo().nospace() << "[AutoTest] subtitle check ok=" << int(error.isEmpty()) << " cues=" << cues.size()
                      << " lastEndMs=" << lastEndMs << " part=" << int(part) << " incomplete=" << incomplete
                      << " splices=" << output.splices << " recL3=" << int(output.recL3);
    if (why) *why = error;
    return error.isEmpty();
}

}

// G: hardware scenario. Included only by the subtitle-enabled application.
#if defined(SUBREC_HAS_SUBTITLE)
#include "capture/autotest_result.h"
#include "capture/autotest_stream_diag.h"
#include "capture/test_hook_gate.h"
#include "recorder/capture_scheduler.h"
#include "recorder/ffrecorder.h"
#include "subtitle/service/subtitle_service.h"
#include "subtitle/service/subtitle_diagnostics.h"
#include "thread/failure_cleanup_deadline.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QElapsedTimer>
#include <QPointer>
#include <QTimer>
#include <algorithm>
#include <functional>
#include <memory>
#include <vector>

inline constexpr int autoTestSubtitleFinishMs = 30000;

inline bool autoTestSubtitleTerminal(const QString &state)
{
    return state == "done" || state == "failed" || state == "unavailable";
}

inline auto trackAutoTestSubtitles(QObject *owner, SubtitleService *service)
{
    auto history = std::make_shared<capture::test::SubtitleAutoTestHistory>();
    if (service) {
        QObject::connect(service, &SubtitleService::changed, owner, [history, service] {
            history->observe(service->state(), service->degradeLevel(), service->degradeReason());
        });
    }
    return history;
}

inline bool autoTestSubtitleOutputCheck(SubtitleService *service, const FFRecorder &recorder,
                                        int expectSplices, QString *why, bool recL3 = false)
{
    const auto tapSplices = recorder.captureScheduler().subtitleSplices();
    const auto deliveredSplices = service ? service->property("subrecDeliveredSplices").toULongLong() : 0;
    qInfo() << "[AutoTest] subtitle splice counts delivered=" << deliveredSplices
            << "tapSplices=" << tapSplices;
    return capture::test::autoTestSubtitleOutputCheck(
        {service ? service->state() : QStringLiteral("unavailable"), service ? service->lastSrtPath() : QString{},
         deliveredSplices, recL3}, expectSplices, why);
}

inline void runSubtitleAutoTest(QObject *owner, SubtitleService *service,
                                std::function<void()> start, std::function<void()> stop,
                                std::function<void()> pause, std::function<void()> ready)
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
        qint64 firstNonEmptyCurrentLineChangedUtcMs = -1;
        int cycles = 0, pauseMs = 0, interval = 0, stopAfterMs = 0;
        std::vector<int> pauseDurationsMs;
        QElapsedTimer streamElapsed;
        capture::test::StreamDisplayRecorder streamDisplay;
        capture::test::StreamDiagOptions streamOptions = capture::test::streamDiagOptions();
        bool streamReported = false;
    };
    const auto state = std::make_shared<State>();
    const auto history = trackAutoTestSubtitles(owner, service);
    state->elapsed.start();
    const int requested = qEnvironmentVariableIntValue("SUBREC_AUTOTEST_RECORD_MS");
    const int recordMs = requested > 0 ? requested : 15000;
    state->cycles = std::max(0, qEnvironmentVariableIntValue("SUBREC_AUTOTEST_PAUSE_CYCLES"));
    const int pauseMs = qEnvironmentVariableIntValue("SUBREC_AUTOTEST_PAUSE_MS");
    state->pauseMs = pauseMs > 0 ? pauseMs : 10000;
    const auto pauseList = qEnvironmentVariable("SUBREC_AUTOTEST_PAUSE_MS_LIST").split(',', Qt::SkipEmptyParts);
    for (const auto &entry : pauseList) {
        bool valid = false;
        const int value = entry.trimmed().toInt(&valid);
        if (valid && value > 0) state->pauseDurationsMs.push_back(value);
    }
    state->interval = std::max(1, recordMs / (state->cycles + 1));
    const int maxPauseMs = state->pauseDurationsMs.empty()
        ? state->pauseMs : *std::max_element(state->pauseDurationsMs.begin(), state->pauseDurationsMs.end());
    state->stopAfterMs = state->cycles > 0
        ? std::max(recordMs, state->interval * state->cycles + maxPauseMs + 100) : recordMs;
    const auto schedulePauses = [state, owner, pause, ready] {
        for (int cycle = 1; cycle <= state->cycles; ++cycle) {
            QTimer::singleShot(state->interval * cycle, Qt::PreciseTimer, owner, [state, owner, pause, ready, cycle] {
                auto &recorder = FFRecorder::getInstance();
                if (state->phase != State::Recording || recorder.captureScheduler().state() != CaptureSchedulerState::Running) return;
                qInfo() << "[AutoTest] pause" << cycle << "at mediaUs/wall"
                        << recorder.mediaClock().nowMediaUs() << av_gettime_relative();
                pause();
                const int pauseDurationMs = cycle <= int(state->pauseDurationsMs.size())
                    ? state->pauseDurationsMs[size_t(cycle - 1)] : state->pauseMs;
                QTimer::singleShot(pauseDurationMs, Qt::PreciseTimer, owner, [state, ready, cycle] {
                    auto &recorder = FFRecorder::getInstance();
                    if (state->phase != State::Recording || recorder.captureScheduler().state() != CaptureSchedulerState::Paused) return;
                    qInfo() << "[AutoTest] resume" << cycle << "at mediaUs/wall"
                            << recorder.mediaClock().nowMediaUs() << av_gettime_relative();
                    ready();
                });
            });
        }
    };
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
    const auto observeCurrentLineChanged = [state, service = QPointer<SubtitleService>(service)] {
        if (!service || service->currentLine().isEmpty()) return;
        if (state->firstNonEmptyCurrentLineChangedUtcMs < 0) {
            state->firstNonEmptyCurrentLineChangedUtcMs = QDateTime::currentMSecsSinceEpoch();
            qInfo() << "[AutoTest] firstNonEmptyCurrentLineChanged utcMs="
                    << state->firstNonEmptyCurrentLineChangedUtcMs;
        }
        if (state->phase == State::Recording) state->sawLine = true;
    };
    QObject::connect(service, &SubtitleService::currentLineChanged, owner,
                     [observeCurrentLineChanged, observeStream] {
                         observeCurrentLineChanged();
                         observeStream();
                     });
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
        size_t cueCount = 0;
        // 仅使用完成状态的最终 SRT，超时或失败时不把旧文件、临时文件当作参照。
        if (service && service->state() == QLatin1String("done")) {
            QFile srt(service->lastSrtPath());
            std::vector<subtitle::Cue> cues;
            if (srt.open(QIODevice::ReadOnly) && subtitle::parseSrt(srt.readAll().toStdString(), cues)) {
                cueCount = cues.size();
                for (const auto &cue : cues)
                    finalCues.push_back({cue.beginMs, cue.endMs, QString::fromStdString(cue.text)});
            }
            const bool noFinalDuringLive = cueCount > 0 && !state->sawLine;
            qInfo() << "[AutoTest] subtitle currentLine=" << state->sawLine << "cues=" << cueCount
                    << "dropped=" << FFRecorder::getInstance().captureScheduler().subtitleDroppedBlocks()
                    << "firstNonEmptyCurrentLineChangedUtcMs=" << state->firstNonEmptyCurrentLineChangedUtcMs
                    << "noFinalDuringLive=" << noFinalDuringLive;
            if (noFinalDuringLive)
                qWarning() << "[AutoTest] noFinalDuringLive cues=" << cueCount;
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
            << "received16k=" << d.received16k << "fed16k=" << d.fed16k << "rtfEwma=" << d.rtfEwma
            << "lagDropEvents=" << d.lagDropEvents << "lagDroppedSamples16k=" << d.lagDroppedSamples16k
            << "tapEmergencyDrops=" << d.tapEmergencyDrops << "backlogSamples48k=" << d.backlogSamples48k
            << "sampledUtcMs=" << d.sampledUtcMs << "lastProgressUtcMs=" << d.lastProgressUtcMs
            << "lastError=" << service->lastError();
    };
    logPhase("starting");
    QObject::connect(timer, &QTimer::timeout, owner,
                     [state, service = QPointer<SubtitleService>(service), stop, exitWith, schedulePauses,
                      history, logPhase, observeStream] {
        if (!service) { exitWith(AutoTestBadEnvironment); return; }
        auto &recorder = FFRecorder::getInstance();
        const auto captureState = recorder.captureScheduler().state();
        if (!recorder.captureError().isEmpty() || captureState == CaptureSchedulerState::Failed
            || (state->phase != State::Finishing && (service->state() == "failed" || service->state() == "unavailable"))) {
            exitWith(AutoTestCaptureError); return;
        }
        switch (state->phase) {
        case State::Starting:
            if (captureState == CaptureSchedulerState::Running) {
                observeStream();
                state->phase = State::Recording;
                state->elapsed.restart(); logPhase("recording");
                schedulePauses();
            } else if (state->elapsed.elapsed() > 20000) exitWith(AutoTestNotRunning);
            break;
        case State::Recording:
            state->sawLine |= !service->currentLine().isEmpty();
            if (state->elapsed.elapsed() >= state->stopAfterMs) {
                state->phase = State::Finishing;
                state->elapsed.restart(); logPhase("finishing");
                stop(); // existing shell stop action and its watchdog
            }
            break;
        case State::Finishing:
            if (state->elapsed.elapsed() >= autoTestSubtitleFinishMs) {
                logPhase("timeout"); exitWith(AutoTestStopTimeout);
            } else if (captureState == CaptureSchedulerState::Idle && autoTestSubtitleTerminal(service->state())) {
                logPhase(service->state() == "done" ? "done" : "failed");
                QString why;
                const bool valid = autoTestSubtitleOutputCheck(service, recorder, 2 * state->cycles, &why, history->recL3);
                if (!valid) qWarning().noquote() << "[AutoTest] subtitle output:" << why;
                const QFileInfo video(recorder.outputPath() + "/" + recorder.outputFileName());
                const bool ok = state->sawLine && valid && video.exists() && video.size() > 0
                    && recorder.captureScheduler().subtitleDroppedBlocks() == 0;
                exitWith(ok ? AutoTestOk : AutoTestNoOutput);
            }
            break;
        }
    });
    timer->start();
    QTimer::singleShot(200, owner, std::move(start));
}
#endif
