#include "subtitle/service/subtitle_job_runner.h"
#include "subtitle/service/subtitle_service.h"
#include "subtitle/service/subtitle_diagnostics.h"
#include "subtitle/host/asr_host_client_factory.h"
#include "subtitle/host/asr_protocol.h"
#include "subtitle/audio/pcm_spool.h"
#include "subtitle/core/subtitle_writers.h"
#include "subtitle/tap/audio_tap.h"
#include "subtitle/live/recording_health.h"
#include "subtitle/subtitle_clock.h"
#include "capture/test_hook_gate.h"
#include "tests/subtitle_models/stream_fixture.h"
#include <QtTest>
#include <QTemporaryDir>
#include <QSettings>
#include <QFile>
#include <QSaveFile>
#include <QThread>
#include <QTimer>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QMap>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <mutex>
#include <thread>
#if SUBREC_TAP_HAS_FFMPEG
extern "C" {
#include <libavutil/frame.h>
#include <libavutil/samplefmt.h>
}
#endif
using namespace subtitle;
namespace subtitle::detail {
std::string runnerStreamFallbackReason(const SubtitleJobRunner *runner, uint64_t job);
}
namespace {
std::filesystem::path pathOf(QString s) { return std::filesystem::u8path(s.toUtf8().toStdString()); }
QByteArray read(QString p) { QFile f(p); if (!f.open(QIODevice::ReadOnly)) return {}; return f.readAll(); }
struct ScopedEnvironment {
    QByteArray name, previous;
    bool wasSet;
    ScopedEnvironment(const char *key, QByteArray value)
        : name(key), previous(qgetenv(key)), wasSet(qEnvironmentVariableIsSet(key)) { qputenv(key, value); }
    ~ScopedEnvironment() { if (wasSet) qputenv(name.constData(), previous); else qunsetenv(name.constData()); }
};
struct ScopedAsrHostCpuCoresOverride {
    bool wasSet = false;
    double previous = 0;

    explicit ScopedAsrHostCpuCoresOverride(double cores)
        : wasSet(capture::test::readTestAsrHostCpuCoresOverride(previous))
    {
        set(cores);
    }
    ~ScopedAsrHostCpuCoresOverride()
    {
        if (wasSet) capture::test::setTestAsrHostCpuCoresOverride(previous);
        else capture::test::clearTestAsrHostCpuCoresOverride();
    }
    void set(double cores) { capture::test::setTestAsrHostCpuCoresOverride(cores); }
};
// Collects log lines (e.g. the runner's "watchdog kill code= 707") while QtTest still prints them.
struct LogCapture {
    static inline QStringList *lines = nullptr;
    static inline QtMessageHandler previous = nullptr;
    static inline std::mutex mutex;
    QStringList captured;
    LogCapture() { lines = &captured; previous = qInstallMessageHandler(handler); }
    ~LogCapture() { qInstallMessageHandler(previous); lines = nullptr; }
    static void handler(QtMsgType type, const QMessageLogContext &context, const QString &message) {
        {
            std::lock_guard lock(mutex);
            if (lines) lines->append(message);
        }
        if (previous) previous(type, context, message);
    }
    int count(const QString &text) const {
        std::lock_guard lock(mutex);
        int n = 0; for (const auto &line : captured) n += line.contains(text); return n;
    }
};
const QByteArray f8Hello = "expect hello\nsend {\"type\":\"hello\",\"protocol\":2,\"backends\":[\"cpu\"],\"features\":[\"stream\"]}\n";
const QByteArray f8PlainLoad = "hb 50\nexpect load\nsend {\"type\":\"loaded\",\"backend\":\"cpu\",\"loadMs\":0}\nexpect open\n";
const QByteArray f8StreamOpen = f8Hello +
    "hb 50\nexpect load\nsend {\"type\":\"loaded\",\"backend\":\"cpu\",\"loadMs\":0,\"streamLoadMs\":0}\nexpect open\n";
const QByteArray f8Stuck = "send {\"type\":\"stream\",\"jobId\":1,\"utt\":0,\"b16k\":0,\"upto16k\":16000,\"text\":\"stuck\"}\n";
const QByteArray f8Progress = "send {\"type\":\"progress\",\"jobId\":1,\"done16k\":200000,\"decodeMsTotal\":10}\n";
QMap<QString, QString> f8Fields(const QString &line) {
    QMap<QString, QString> fields;
    for (const auto &field : line.split(' ')) {
        const auto separator = field.indexOf('=');
        if (separator > 0) fields.insert(field.left(separator), field.mid(separator + 1));
    }
    return fields;
}
QTimer *runnerPoll(SubtitleJobRunner &runner) {
    for (auto *timer : runner.findChildren<QTimer *>())
        if (timer->isActive() && !timer->isSingleShot()) return timer;
    return nullptr;
}
// A self-executable fake host, like the relay below, records the actual wire
// request atomically so tests never observe a partially written JSON document.
int captureRequests(const QString &path) {
    auto send = [](const proto::Message &message) { std::cout << proto::encode(message) << '\n' << std::flush; };
    std::string line;
    while (std::getline(std::cin, line)) {
        Status error;
        auto message = proto::decode(line, &error);
        if (!message) return 3;
        if (std::holds_alternative<proto::Hello>(*message)) {
            proto::Hello hello; hello.version = "request-capture"; hello.backends = {"cpu"};
            if (qEnvironmentVariableIsSet("SUBREC_D_CAPTURE_STREAM_FEATURE")) hello.features = {"stream"};
            send(hello);
        } else if (std::holds_alternative<proto::Load>(*message)) {
            QSaveFile file(path);
            if (!file.open(QIODevice::WriteOnly) || file.write(line.data(), qint64(line.size())) != qint64(line.size()) || !file.commit()) return 4;
            proto::Loaded loaded; loaded.backend = "cpu"; send(loaded);
        } else if (auto finish = std::get_if<proto::Finish>(&*message)) {
            proto::Done done; done.jobId = finish->jobId; send(done);
        } else if (std::holds_alternative<proto::Quit>(*message)) return 0;
    }
    return 0;
}
int replayWithCapture(const QString &scriptPath, const QString &loadPath) {
    QProcess child;
    child.setProcessChannelMode(QProcess::ForwardedChannels);
    child.start(FAKEHOST_EXE, {"--script=" + scriptPath});
    if (!child.waitForStarted()) return 2;
    QObject::connect(&child, &QProcess::finished, qApp, [&](int code, QProcess::ExitStatus status) {
        if (status == QProcess::CrashExit) std::abort();
        std::_Exit(code);
    });
    std::thread reader([&] {
        std::string line;
        while (std::getline(std::cin, line)) {
            if (!loadPath.isEmpty() && line.find("\"type\":\"load\"") != std::string::npos) {
                QSaveFile f(loadPath);
                if (f.open(QIODevice::WriteOnly)) {
                    f.write(line.data(), qint64(line.size()));
                    f.commit();
                }
            }
            QByteArray bytes(line.data(), qsizetype(line.size()));
            bytes.append('\n');
            QMetaObject::invokeMethod(&child, [&child, bytes] {
                if (child.state() == QProcess::Running) child.write(bytes);
            }, Qt::QueuedConnection);
        }
        QMetaObject::invokeMethod(&child, [&child] {
            if (child.state() == QProcess::Running) child.closeWriteChannel();
        }, Qt::QueuedConnection);
    });
    reader.detach();
    return qApp->exec();
}
EngineRequest makeStreamRequest(const std::string &language = "zh") {
    EngineRequest request;
    request.engineId = "fake";
    request.language = language;
    request.vad.minSpeechMs = 64;
    request.vad.minSilenceMs = 64;
    request.vad.speechPadMs = 0;
    StreamRequest stream;
    stream.engineId = "sherpa-onnx";
    stream.modelId = "stream-test";
    stream.kind = "zipformer2-ctc";
    request.stream = stream;
    return request;
}
struct Factory : AsrHostClientFactory {
    int launches = 0;
    std::function<QString(int)> options = [](int) { return QString("rtf=0.1"); };
    QString script;
    std::function<QString(int)> scriptForLaunch;
    QString loadCaptureDir;
    std::vector<std::pair<qint64, qint64>> lastBusy;   // per launch: the last busy [b16k, e16k) the host sent
    QString loadPath(int launch) const { return loadCaptureDir + QString("/load-%1.json").arg(launch); }
    std::unique_ptr<AsrHostClient> create(const QString &role) override {
        const QString launchScript = scriptForLaunch ? scriptForLaunch(launches) : script;
        std::unique_ptr<AsrHostClient> c;
        if (!launchScript.isEmpty() && !loadCaptureDir.isEmpty()) {
            c = std::make_unique<AsrHostClient>(QCoreApplication::applicationFilePath());
            c->setRole(role);
            c->setExtraArguments({"--replay-script=" + launchScript, "--record-load=" + loadPath(launches)});
        } else {
            c = std::make_unique<AsrHostClient>(launchScript.isEmpty() ? ASR_EXE : FAKEHOST_EXE);
            c->setRole(role);
            c->setExtraArguments(launchScript.isEmpty() ? QStringList{"--engine=fake", "--fake=" + options(launches)} : QStringList{"--script=" + launchScript});
        }
        lastBusy.resize(launches + 1, {-1, -1});
        QObject::connect(c.get(), &AsrHostClient::busy, c.get(), [this, launch = launches](qint64 b, qint64 e, qint64) { lastBusy[launch] = {b, e}; });
        ++launches; return c;
    }
};
struct Fixture {
    QTemporaryDir dir;
    PcmSpool spool;
    Factory factory;
    SubtitleJobRunner runner{&factory};
    QSignalSpy finished{&runner, &SubtitleJobRunner::jobFinished};
    QSignalSpy failed{&runner, &SubtitleJobRunner::jobFailed};
    QSignalSpy levels{&runner, &SubtitleJobRunner::levelChanged};
    QSignalSpy restarts{&runner, &SubtitleJobRunner::hostRestarting};
    QSignalSpy splits{&runner, &SubtitleJobRunner::currentSplitChanged};
    QString wav = dir.filePath("record.wav"), video = dir.filePath("record.mp4"), srt = dir.filePath("record.srt");
    qint64 total = 0;
    Fixture(int segments = 5, int speech = 5120) {
        if (!spool.create(pathOf(wav)).ok()) qFatal("create spool");
        std::vector<float> pcm(speech + 5120);
        for (int seg = 0; seg < segments; ++seg) {
            for (int n = 0; n < speech; ++n) pcm[n] = float(0.8 * std::sin(6.283185307 * 440 * n / 16000));
            std::fill(pcm.begin() + speech, pcm.end(), 0.f);
            if (!spool.append(pcm.data(), pcm.size()).ok()) qFatal("append spool");
        }
        total = spool.writtenSamples(); spool.publish(total); spool.finalize();
    }
    ~Fixture() { runner.shutdown(0); QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete); }
    void submit(bool live = true, LiveConfig config = {}) {
        config.partialIntervalMs = 0; runner.setLiveConfig(config);
        EngineRequest request; request.engineId = "fake"; request.vad.minSpeechMs = 64; request.vad.minSilenceMs = 64; request.vad.speechPadMs = 0;
        runner.submit(1, video, wav, request, {}, live); runner.notifyCommitted(1, total);
    }
    int cues(QString file = {}) {
        if (file.isEmpty()) file = srt;
        std::vector<Cue> out; auto bytes = read(file); if (bytes.isEmpty() || !parseSrt(bytes.toStdString(), out)) return 0;
        return int(out.size());
    }
    bool hasLevel(int l) { for (auto &args : levels) if (args[1].toInt() == l) return true; return false; }
    bool hasError(int c) { for (auto &args : failed) if (args[1].toInt() == c) return true; return false; }
    void finish() { runner.finishJob(1, total, true); }
    // Live job whose audio is committed by the test, as during a real recording.
    void submitLive(int partialIntervalMs) {
        LiveConfig config; config.partialIntervalMs = partialIntervalMs; runner.setLiveConfig(config);
        EngineRequest request; request.engineId = "fake"; request.vad.minSpeechMs = 64; request.vad.minSilenceMs = 64; request.vad.speechPadMs = 0;
        runner.submit(1, video, wav, request, {}, true);
    }
};
struct RecProbeFixture {
    static constexpr int windowMs = 1250, probeMs = 2 * windowMs;
    ScopedEnvironment scale{"SUBREC_TEST_ASR_TIME_SCALE", "0.125"};
    ScopedAsrHostCpuCoresOverride cpu{0.5};
    LogCapture log;
    SubtitleService service;
    RecordingEvidenceCollector collector;
    RecorderHealth health;
    QTimer sampler;
    QElapsedTimer elapsed;
    int64_t tick = 0;
    bool running = true, lossy = true, pairRate = false;

    void sample(int skipped) {
        const auto now = SteadyClock{}.nowMs();
        if (running) {
            health.videoFrames += 15;
            tick += 15 + skipped;
            if (skipped) {
                const auto last = tick - skipped - 1, lastUs = last * 1000000 / 30, mediaUs = tick * 1000000 / 30;
                if (pairRate && skipped == 1) {
                    collector.observe(now, lastUs, RecordingSlot::Early, last, 0, {last, lastUs - 16000, lastUs, 33333});
                    ++health.videoTickDrops;
                }
                collector.observe(now, mediaUs, RecordingSlot::Lagged, tick, skipped, {last, lastUs, mediaUs, 33333});
                health.videoTickDrops += skipped;
            }
        }
        collector.advance(now, health.videoFrames, health.videoTickDrops, running);
        service.onRecorderHealth(health, collector.snapshot());
    }
    void start(const QString &video) {
        auto tap = service.beginRecording(pathOf(video)); QVERIFY(tap);
        collector.reset(1);
        QObject::connect(&sampler, &QTimer::timeout, &service, [this] { sample(lossy ? (pairRate ? 1 : 2) : 0); });
        sampler.start(50);
        QTRY_COMPARE_WITH_TIMEOUT(service.degradeLevel(), 3, 5000);
        elapsed.start();
        cpu.set(0);
        QCOMPARE(service.degradeReason(), QStringLiteral("优先保证录制流畅"));
        QCOMPARE(log.count("[SubDiag:rec] probe start"), 1);
        QVERIFY(log.count(pairRate ? "qualification= pair_rate" : "qualification= sustained_loss") > 0);
    }
    ~RecProbeFixture() {
        sampler.stop();
        if (service.state() != "done") service.endRecording(false);
        service.shutdown(100);
    }
};
}
class ServiceTests : public QObject {
    Q_OBJECT
    QTemporaryDir settingsDir;
    QString settingsPath;
    void serviceSettings(QString fake = "rtf=0.1") {
        settingsPath = settingsDir.filePath("settings.ini");
        QSettings settings(settingsPath, QSettings::IniFormat); settings.clear();
        settings.setValue("asr/mode", "live"); settings.setValue("asr/engineId", "fake"); settings.setValue("asr/partialIntervalMs", 0); settings.sync();
        qputenv("SUBREC_TEST_ASR_SETTINGS", settingsPath.toUtf8()); qputenv("SUBREC_TEST_ASR_EXE", ASR_EXE); qputenv("SUBREC_TEST_ASR_FAKE", fake.toUtf8());
    }
    QString replay(QByteArray body) {
        return replayNamed("replay", body);
    }
    QString replayNamed(QString name, QByteArray body) {
        auto p = settingsDir.filePath(name); QFile f(p); if (!f.open(QIODevice::WriteOnly)) qFatal("script"); f.write(body); f.close(); return p;
    }
    void startF8Band(Fixture &fixture, const QByteArray &afterAppend = {}) {
        const auto first = replayNamed("f8-band", f8StreamOpen + f8Stuck + f8Progress + "expect append\n" + afterAppend);
        const auto restart = replayNamed("f8-restart", f8Hello + f8PlainLoad);
        fixture.factory.scriptForLaunch = [=](int launch) { return launch == 0 ? first : restart; };
        const auto diagnostics = runnerProgressDiagnostics(&fixture.runner);
        LiveConfig config; config.partialIntervalMs = 0; config.appendThrottleMs = 0;
        fixture.runner.setLiveConfig(config);
        fixture.runner.submit(1, fixture.video, fixture.wav, makeStreamRequest(), {}, true);
        fixture.runner.notifyCommitted(1, 16000);
        QTRY_COMPARE_WITH_TIMEOUT(diagnostics->streamN.load(), uint64_t(1), 5000);
        fixture.runner.notifyCommitted(1, 96000);
    }
    QJsonObject capturedLoadRequest(const QString &path) {
        return QJsonDocument::fromJson(read(path)).object()["request"].toObject();
    }
    void checkStreamLoad(StreamModelFixture &models, const QString &name, const QString &selection,
                         bool expectStream, int silence = -1, const QString &language = "zh") {
        serviceSettings();
        QSettings cfg(settingsPath, QSettings::IniFormat);
        cfg.setValue("asr/modelId", models.mainId);
        cfg.setValue("asr/language", language);
        cfg.setValue("asr/maxSegmentMs", 8200);
        if (!selection.isEmpty()) cfg.setValue("asr/streamModelId", selection);
        if (silence >= 0) cfg.setValue("asr/streamEndpointSilenceMs", silence);
        cfg.sync();
        const auto capturePath = settingsDir.filePath(name + ".load.json");
        ScopedEnvironment capture("SUBREC_D_CAPTURE_REQUEST", capturePath.toUtf8());
        ScopedEnvironment feature("SUBREC_D_CAPTURE_STREAM_FEATURE", "1");
        ScopedEnvironment executable("SUBREC_TEST_ASR_EXE", QCoreApplication::applicationFilePath().toUtf8());
        QStringList requested;
        SubtitleService service;
        service.setEngineRequestProvider([&](const QString &id) {
            requested.append(id);
            return models.manager->engineRequestFor(id);
        });
        auto tap = service.beginRecording(pathOf(settingsDir.filePath(name + ".mp4")));
        QVERIFY(tap);
        QTRY_VERIFY_WITH_TIMEOUT(!read(capturePath).isEmpty(), 5000);
        const auto request = capturedLoadRequest(capturePath);
        QCOMPARE(request["modelId"].toString(), models.mainId);
        QCOMPARE(request["language"].toString(), language);
        QCOMPARE(request.contains("stream"), expectStream);
        const bool enabled = !selection.isEmpty() && language == "zh";
        QCOMPARE(requested, (enabled ? QStringList{models.mainId, selection} : QStringList{models.mainId}));
        QCOMPARE(serviceDiagnostics(&service).streamFallbackReason,
                 enabled && !expectStream ? std::string("missing") : std::string{});
        if (expectStream) {
            const auto stream = request["stream"].toObject();
            QCOMPARE(stream["modelId"].toString(), selection);
            QCOMPARE(stream["kind"].toString(), QString("paraformer"));
            QCOMPARE(stream["threads"].toInt(), 1);
            QCOMPARE(stream["engineId"].toString(), QString("sherpa-onnx"));
            QCOMPARE(pathOf(stream["modelDir"].toString()), pathOf(models.env.root.filePath(selection)));
            const auto endpoint = stream["endpoint"].toObject();
            QCOMPARE(endpoint["rule1SilenceMs"].toInt(), 2400);
            QCOMPARE(endpoint["rule2SilenceMs"].toInt(), std::max(500, silence));
            QCOMPARE(endpoint["rule3MaxMs"].toInt(), 8200);
        }
        QCOMPARE(service.state(), QString("live"));
        QCOMPARE(service.lastError(), QString{});
        service.endRecording(false);
        QTRY_COMPARE_WITH_TIMEOUT(service.state(), QString("idle"), 5000);
        service.shutdown(100);
    }
    void verifyIntervals(Fixture &f, int count, bool poison = false) {
        auto doc = QJsonDocument::fromJson(read(f.dir.filePath("record.subrec.json"))).object();
        QVERIFY(!doc["incomplete"].toBool());
        auto segments = doc["segments"].toArray();
        // The sidecar also retains poison intervals; SRT contains only recognized speech.
        QCOMPARE(f.cues(), count);
        std::vector<Cue> cues; QVERIFY(parseSrt(read(f.srt).toStdString(), cues));
        qint64 previous = -1; int index = 0;
        for (const auto &cue : cues) {
            const int expected = poison && index >= 3 ? index + 1 : index;
            QCOMPARE(cue.beginMs, int64_t(expected * 640)); QCOMPARE(cue.endMs, int64_t(expected * 640 + 320));
            QVERIFY(cue.beginMs >= previous); previous = cue.endMs; ++index;
        }
        QVERIFY(segments.size() >= count);
    }
    // The sidecar's single poison entry (negative id); every final lies outside it.
    std::pair<qint64, qint64> poisonInterval(Fixture &f) {
        const auto segments = QJsonDocument::fromJson(read(f.dir.filePath("record.subrec.json"))).object()["segments"].toArray();
        std::pair<qint64, qint64> poison{-1, -1}; int count = 0;
        for (const auto &s : segments) if (s.toObject()["id"].toInteger() < 0) { ++count; poison = {s.toObject()["begin16k"].toInteger(), s.toObject()["end16k"].toInteger()}; }
        if (count != 1) return {-1, -1};
        for (const auto &s : segments) {
            const auto o = s.toObject();
            if (o["id"].toInteger() >= 0 && o["end16k"].toInteger() > poison.first && o["begin16k"].toInteger() < poison.second) return {-2, -2};
        }
        return poison;
    }
    int errorCount(Fixture &f, int c) { int n = 0; for (auto &args : f.failed) if (args[1].toInt() == c) ++n; return n; }
private slots:
    void init() {
        qRegisterSubtitleMetaTypes(); qputenv("SUBREC_AUTOTEST_SCENARIO", "subtitle-d"); qputenv("SUBREC_TEST_ASR_TIME_SCALE", "0.02");
        qunsetenv("SUBREC_D_FAULT_ATTEMPTS"); qunsetenv("SUBREC_D_REPLAY_SCRIPT"); qunsetenv("SUBREC_D_CAPTURE_STREAM_FEATURE"); qunsetenv("SUBREC_TEST_ASR_EXE"); qunsetenv("SUBREC_TEST_ASR_FAKE"); qunsetenv("SUBREC_TEST_ASR_SETTINGS");
    }
    void realtime_finalize() {
        Fixture f; QElapsedTimer elapsed; elapsed.start(); f.submit();
        QTRY_VERIFY_WITH_TIMEOUT(f.cues(f.srt + ".part") >= 1, 600);
        QVERIFY(elapsed.elapsed() <= 600);
        QTRY_COMPARE_WITH_TIMEOUT(f.cues(f.srt + ".part"), 5, 2000); QVERIFY(elapsed.elapsed() < 2000);
        QVERIFY(!QFileInfo::exists(f.srt)); f.finish(); QTRY_COMPARE(f.finished.size(), 1); verifyIntervals(f, 5);
    }
    void rtf_l1() {
        Fixture f; f.factory.options = [](int) { return "rtf=0.8"; }; f.submit();
        QTRY_VERIFY_WITH_TIMEOUT(f.hasLevel(1), 4000); QVERIFY(!f.hasLevel(2)); f.finish(); QTRY_COMPARE(f.finished.size(), 1); verifyIntervals(f, 5);
    }
    void rtf_l2() {
        Fixture f; f.factory.options = [](int) { return "rtf=1.5"; }; f.submit();
        QTRY_VERIFY_WITH_TIMEOUT(f.hasLevel(2), 5000); f.finish(); QTRY_COMPARE(f.finished.size(), 1); verifyIntervals(f, 5);
    }
    void crash_recovery() {
        Fixture f; f.factory.options = [](int attempt) { return attempt == 0 ? "crashAtSeg=3" : "rtf=0"; }; f.submit(); f.finish();
        QTRY_COMPARE_WITH_TIMEOUT(f.finished.size(), 1, 5000); QCOMPARE(f.factory.launches, 2); QCOMPARE(f.restarts.size(), 1); verifyIntervals(f, 5);
    }
    void hang_recovery() {
        Fixture f; f.factory.options = [](int attempt) { return attempt == 0 ? "hangAtSeg=3" : "rtf=0"; }; f.submit(); f.finish();
        QTRY_COMPARE_WITH_TIMEOUT(f.finished.size(), 1, 6000); QCOMPARE(f.factory.launches, 2); QCOMPARE(f.restarts.size(), 1); verifyIntervals(f, 5);
    }
    void poison_segment() {
        Fixture f; f.factory.options = [](int attempt) { return attempt == 0 ? "crashAtSeg=3" : attempt == 1 ? "crashAtSeg=0" : "rtf=0"; };
        f.submit(); f.finish(); QTRY_COMPARE_WITH_TIMEOUT(f.finished.size(), 1, 5000); QCOMPARE(f.factory.launches, 3); QVERIFY(f.hasError(611)); verifyIntervals(f, 4, true);
    }
    void poison_final_interval() {
        // WP-B2 regression: two final-stage crashes on the same [b, e) are judged poison exactly as
        // before — only on the second crash, skipping precisely that interval.
        Fixture f; f.factory.options = [](int attempt) { return attempt == 0 ? "crashAtSeg=3" : attempt == 1 ? "crashAtSeg=0" : "rtf=0"; };
        int poisonAtLaunch = -1;
        QObject::connect(&f.runner, &SubtitleJobRunner::jobFailed, [&](quint64, int code) { if (code == 611 && poisonAtLaunch < 0) poisonAtLaunch = f.factory.launches; });
        f.submit(); f.finish(); QTRY_COMPARE_WITH_TIMEOUT(f.finished.size(), 1, 5000); QCOMPARE(f.factory.launches, 3);
        QCOMPARE(errorCount(f, 611), 1); QCOMPARE(poisonAtLaunch, 2);
        const auto first = f.factory.lastBusy[0], second = f.factory.lastBusy[1];
        QVERIFY(first.first >= 0); QCOMPARE(second, first);
        QCOMPARE(poisonInterval(f), first);
        verifyIntervals(f, 4, true);
    }
    void poison_partial_segment() {
        // WP-B2: the host crashes twice on the same, still open segment (partial stage). Audio keeps
        // arriving, so each partial busy ends at a different committed watermark; the segment must
        // still be judged poison and skipped instead of burning restarts towards L3.
        Fixture f(1, 64000); f.factory.options = [](int attempt) { return attempt < 2 ? "crashAtSeg=0" : "rtf=0"; };
        LiveConfig config; config.partialIntervalMs = 100; f.runner.setLiveConfig(config);
        EngineRequest request; request.engineId = "fake"; request.vad.minSpeechMs = 64; request.vad.minSilenceMs = 64; request.vad.speechPadMs = 0;
        int poisonAtLaunch = -1;
        QObject::connect(&f.runner, &SubtitleJobRunner::jobFailed, [&](quint64, int code) { if (code == 611 && poisonAtLaunch < 0) poisonAtLaunch = f.factory.launches; });
        f.runner.submit(1, f.video, f.wav, request, {}, true);
        qint64 committed = 3200; f.runner.notifyCommitted(1, committed);
        QTimer feed; feed.setInterval(20);   // real-time arrival: 20 ms per tick
        QObject::connect(&feed, &QTimer::timeout, [&] { committed = std::min(f.total, committed + 320); f.runner.notifyCommitted(1, committed); });
        feed.start();
        QTRY_COMPARE_WITH_TIMEOUT(f.factory.launches, 3, 5000);
        QVERIFY(committed < 64000);          // both crashes happened while the segment was still open
        feed.stop(); f.runner.notifyCommitted(1, f.total); f.finish();
        QTRY_COMPARE_WITH_TIMEOUT(f.finished.size(), 1, 8000);
        QCOMPARE(f.restarts.size(), 2); QVERIFY(f.hasError(611)); QVERIFY(!f.hasLevel(3)); QVERIFY(!f.hasLevel(4));
        // The first crash is not poison; the second, same segment start with a different end, is.
        QCOMPARE(errorCount(f, 611), 1); QCOMPARE(poisonAtLaunch, 2);
        const auto first = f.factory.lastBusy[0], second = f.factory.lastBusy[1];
        QVERIFY(first.first >= 0); QCOMPARE(second.first, first.first);
        QVERIFY2(second.second != first.second, "partial busy ends must differ, else the old [b, e) rule also matches");
        // Skip from the segment start to the farther of the two in-flight ends.
        QCOMPARE(poisonInterval(f), std::make_pair(first.first, std::max(first.second, second.second)));
    }
    void partial_drop_stall_no_timeout() {
        // B2b: every partial is dropped (B1), then audio stops while the segment is still open. The
        // last busy is never answered, but the host owes nothing until it gets new audio: no 707 and
        // no restart, however long the stall.
        ScopedEnvironment drop("SUBREC_ASR_FAKE_PARTIAL_FAIL", "1000000");
        LogCapture log; Fixture f(1, 64000); f.submitLive(100);
        qint64 committed = 3200; f.runner.notifyCommitted(1, committed);
        QTimer feed; feed.setInterval(20);
        QObject::connect(&feed, &QTimer::timeout, [&] { committed += 320; f.runner.notifyCommitted(1, committed); });
        feed.start();
        QTRY_VERIFY_WITH_TIMEOUT(!f.factory.lastBusy.empty() && f.factory.lastBusy[0].first >= 0, 3000);
        feed.stop(); QVERIFY(committed < 64000);
        // The last busy is a (dropped) partial covering all committed audio of the open segment.
        QTRY_COMPARE_WITH_TIMEOUT(f.factory.lastBusy[0].second, committed, 3000);
        // Scaled clock: the 10 s minimum decode timeout is 200 ms; the partial's own limit is 3x its audio.
        const int limitMs = int(std::max<qint64>(200, (committed - f.factory.lastBusy[0].first) * 3 / 16));
        QTest::qWait(3 * limitMs + 1000);
        QCOMPARE(f.factory.launches, 1); QCOMPARE(f.restarts.size(), 0); QCOMPARE(log.count("watchdog kill"), 0);
        QCOMPARE(f.cues(f.srt + ".part"), 0);   // no final either: the segment is still open
        // Audio resumes and the recording ends normally on the same host.
        f.runner.notifyCommitted(1, f.total); f.finish();
        QTRY_COMPARE_WITH_TIMEOUT(f.finished.size(), 1, 8000);
        QCOMPARE(f.factory.launches, 1); QCOMPARE(f.restarts.size(), 0); QCOMPARE(f.cues(), 1);
    }
    void partial_hang_timeout() {
        // B2b counterpart: the host really hangs inside a partial while audio keeps arriving, so the
        // decode deadline still fires (707), the host restarts and the job completes.
        LogCapture log; Fixture f(1, 64000); f.factory.options = [](int attempt) { return attempt == 0 ? "hangAtSeg=0" : "rtf=0"; };
        f.submitLive(100);
        qint64 committed = 3200; f.runner.notifyCommitted(1, committed);
        QTimer feed; feed.setInterval(20);
        QObject::connect(&feed, &QTimer::timeout, [&] { committed = std::min(f.total, committed + 320); f.runner.notifyCommitted(1, committed); });
        feed.start();
        QTRY_COMPARE_WITH_TIMEOUT(f.factory.launches, 2, 8000);
        QVERIFY(committed < 64000);   // killed while the segment was open, i.e. inside the partial
        QCOMPARE(log.count("watchdog kill code= 707"), 1); QCOMPARE(f.restarts.size(), 1);
        feed.stop(); f.runner.notifyCommitted(1, f.total); f.finish();
        QTRY_COMPARE_WITH_TIMEOUT(f.finished.size(), 1, 8000); QCOMPARE(f.factory.launches, 2); QCOMPARE(f.cues(), 1);
    }
    void splice_final_hang_timeout() {
        // B2b: a pause splices the open segment and the host hangs decoding that final. No audio
        // follows, but a final is owed at the splice point, so the deadline still fires (707).
        LogCapture log; Fixture f(1, 64000); f.factory.options = [](int attempt) { return attempt == 0 ? "hangAtSeg=0" : "rtf=0"; };
        f.submitLive(0);
        qint64 committed = 3200; f.runner.notifyCommitted(1, committed);
        QTimer feed; feed.setInterval(20);
        QObject::connect(&feed, &QTimer::timeout, [&] { committed += 320; f.runner.notifyCommitted(1, committed); });
        feed.start(); QTest::qWait(200); feed.stop();
        f.runner.notifySplice(1, committed);
        QTRY_COMPARE_WITH_TIMEOUT(f.factory.launches, 2, 8000);
        QCOMPARE(f.factory.lastBusy[0].first, qint64(0)); QVERIFY(f.factory.lastBusy[0].second <= committed);
        QCOMPARE(log.count("watchdog kill code= 707"), 1); QCOMPARE(f.restarts.size(), 1);
        f.runner.notifyCommitted(1, f.total); f.finish();
        QTRY_COMPARE_WITH_TIMEOUT(f.finished.size(), 1, 8000); QCOMPARE(f.factory.launches, 2);
    }
    void oom_l1_l3() {
        Fixture f; f.factory.options = [](int attempt) { return attempt == 0 ? "oomAtSeg=3" : attempt == 1 ? "oomAtSeg=0" : "rtf=0"; };
        f.submit(); QTRY_VERIFY(f.hasLevel(3)); QVERIFY(f.hasLevel(1)); QCOMPARE(f.factory.launches, 2);
        f.finish(); QTRY_COMPARE(f.finished.size(), 1); verifyIntervals(f, 5);
    }
    void illegal_instruction() {
        Fixture f; f.factory.options = [](int) { return "illegalInstr"; }; f.submit();
        QTRY_VERIFY(f.hasError(710)); QTest::qWait(150); QCOMPARE(f.factory.launches, 1); QCOMPARE(f.restarts.size(), 0);
    }
    void protocol_exit_191() {
        Fixture f; f.factory.script = replay("expect hello\nreply-hello\nexit 703\n"); f.submit();
        QTRY_VERIFY(f.restarts.size() >= 1); QVERIFY(!f.hasError(305));
        // A new child reads the new script, so a protocol exit recovers normally.
        f.factory.script = replay("expect hello\nreply-hello\nexpect load\nsend {\"type\":\"loaded\",\"backend\":\"cpu\",\"loadMs\":0}\nexpect finish\nsend {\"type\":\"done\",\"jobId\":1}\n");
        f.finish(); QTRY_COMPARE(f.finished.size(), 1);
    }
    void end_false() { Fixture f; f.submit(); QTRY_COMPARE(f.cues(f.srt + ".part"), 5); f.runner.finishJob(1, f.total, false); QTRY_VERIFY(f.hasError(600)); QVERIFY(!QFileInfo::exists(f.srt)); QVERIFY(QFileInfo::exists(f.srt + ".part")); }
    void shutdown_incomplete() {
        Fixture f; f.factory.options = [](int) { return "hangAtSeg=3"; }; f.submit();
        QTRY_COMPARE(f.cues(f.srt + ".part"), 3); f.finish(); QElapsedTimer t; t.start(); f.runner.shutdown(80); QVERIFY(t.elapsed() < 700);
        QVERIFY(f.hasError(602)); QCOMPARE(f.cues(), 3); QVERIFY(QJsonDocument::fromJson(read(f.dir.filePath("record.subrec.json"))).object()["incomplete"].toBool());
    }
    void current_split() {
        Fixture f;
        f.factory.script = replay("expect hello\nreply-hello\nexpect load\nsend {\"type\":\"loaded\",\"backend\":\"cpu\",\"loadMs\":0}\nexpect open\nsend {\"type\":\"partial\",\"jobId\":1,\"id\":0,\"b16k\":0,\"upto16k\":16000,\"text\":\"hello\",\"seq\":0}\nsend {\"type\":\"partial\",\"jobId\":1,\"id\":0,\"b16k\":0,\"upto16k\":16000,\"text\":\"hello\",\"seq\":1}\nsend {\"type\":\"partial\",\"jobId\":1,\"id\":0,\"b16k\":0,\"upto16k\":16000,\"text\":\"hello world\",\"seq\":2}\n");
        LiveConfig config; config.agreementN = 3; f.submit(true, config);
        QTRY_VERIFY(f.splits.size() >= 2);
        QCOMPARE(f.splits[0][1].toString(), QString{}); QCOMPARE(f.splits[0][2].toString(), QString("hello"));
        QCOMPARE(f.splits.last()[1].toString(), QString("hello")); QCOMPARE(f.splits.last()[2].toString(), QString(" world"));
        f.runner.onPauseSplice(1); QCOMPARE(f.splits.last()[1].toString(), QString{}); QCOMPARE(f.splits.last()[2].toString(), QString{});
    }
    void pause_splice_late_commit() {
        Fixture fixture(1, 32000);
        QSignalSpy lines(&fixture.runner, &SubtitleJobRunner::currentLineChanged);
        constexpr qint64 splice = 16000;
        fixture.submitLive(100);
        fixture.runner.notifyCommitted(1, splice - 320);
        QTRY_VERIFY(!lines.isEmpty());
        QVERIFY(!lines.last()[1].toString().isEmpty());

        fixture.runner.notifySplice(1, splice);
        QVERIFY(lines.last()[1].toString().isEmpty());
        lines.clear();
        fixture.runner.notifyCommitted(1, splice);
        fixture.runner.notifyCommitted(1, splice + 1);
        QTRY_COMPARE(fixture.cues(fixture.srt + ".part"), 1);
        QCOMPARE(fixture.factory.lastBusy.front().second, splice);
        QTest::qWait(100);
        QVERIFY(lines.isEmpty());

        fixture.runner.notifyCommitted(1, splice + 2);
        QTRY_VERIFY(!lines.isEmpty());
        QVERIFY(!lines.last()[1].toString().isEmpty());
        fixture.finish();
        QTRY_COMPARE(fixture.finished.size(), 1);
    }
    void stream_stub_forwarding() {
        // Runner forwards active-job stream messages to SubtitleMerger::onStream and records A9 counters;
        // fault disables streaming and ignores subsequent stream updates.
        LogCapture log; Fixture f;
        f.factory.script = replay("expect hello\nsend {\"type\":\"hello\",\"protocol\":2,\"backends\":[\"cpu\"],\"features\":[\"stream\"]}\n"
            "expect load\nsend {\"type\":\"loaded\",\"backend\":\"cpu\",\"loadMs\":0,\"streamLoadMs\":0}\nexpect open\n"
            "send {\"type\":\"stream\",\"jobId\":1,\"utt\":0,\"b16k\":0,\"upto16k\":8000,\"text\":\"today\"}\n"
            "send {\"type\":\"stream\",\"jobId\":9,\"utt\":0,\"b16k\":0,\"upto16k\":8000,\"text\":\"other job\"}\n"
            "send {\"type\":\"stream\",\"jobId\":1,\"utt\":0,\"b16k\":0,\"upto16k\":16000,\"text\":\"to day\"}\n"
            "send {\"type\":\"stream\",\"jobId\":1,\"utt\":0,\"b16k\":0,\"upto16k\":16000,\"fault\":\"engine exception\"}\n"
            "send {\"type\":\"stream\",\"jobId\":1,\"utt\":1,\"b16k\":16000,\"upto16k\":24000,\"text\":\"after fault\"}\n"
            "send {\"type\":\"progress\",\"jobId\":1,\"done16k\":24000,\"decodeMsTotal\":10}\n");
        const auto diagnostics = runnerProgressDiagnostics(&f.runner);
        LiveConfig config; config.partialIntervalMs = 0; f.runner.setLiveConfig(config);
        f.runner.submit(1, f.video, f.wav, makeStreamRequest(), {}, true);
        f.runner.notifyCommitted(1, f.total);
        QTRY_COMPARE(diagnostics->job.load(), uint64_t(1));
        QCOMPARE(diagnostics->streamN.load(), uint64_t(2));
        QCOMPARE(diagnostics->streamRevisions.load(), uint64_t(1));
        QCOMPARE(log.count("[SubDiag:stream] fault"), 1);
        QCOMPARE(detail::runnerStreamFallbackReason(&f.runner, 1), std::string("fault"));
        // T17 有意把 T14 的“不改显示”改为真实上屏；T19 仍过滤异 Job 与 fault 后的消息。
        QCOMPARE(f.splits.size(), 2);
        QCOMPARE(f.splits[0][1].toString() + f.splits[0][2].toString(), QString("today"));
        QCOMPARE(f.splits[1][1].toString() + f.splits[1][2].toString(), QString("to day"));
        QCOMPARE(f.failed.size(), 0); QCOMPARE(f.factory.launches, 1);
        QCOMPARE(diagnostics->streamKills.load(), uint64_t(0)); QCOMPARE(diagnostics->streamLagMaxSec.load(), 0.0);
    }
    void stream_features_missing_baseline() {
        Fixture f;
        f.factory.loadCaptureDir = f.dir.path();
        f.factory.script = replayNamed("stream-features-missing",
            "expect hello\nreply-hello\n"
            "expect load\nsend {\"type\":\"loaded\",\"backend\":\"cpu\",\"loadMs\":0}\nexpect open\n");
        LiveConfig config; config.partialIntervalMs = 0; f.runner.setLiveConfig(config);
        f.runner.submit(1, f.video, f.wav, makeStreamRequest(), {}, true);
        f.runner.notifyCommitted(1, f.total);
        QTRY_VERIFY_WITH_TIMEOUT(!f.levels.isEmpty() && !read(f.factory.loadPath(0)).isEmpty(), 5000);
        const auto request = capturedLoadRequest(f.factory.loadPath(0));
        QVERIFY(!request.isEmpty());
        QVERIFY(!request.contains("stream"));
        QCOMPARE(f.failed.size(), 0);
        QCOMPARE(f.factory.launches, 1);
        QCOMPARE(detail::runnerStreamFallbackReason(&f.runner, 1), std::string("features"));
    }
    void stream_load_with_feature() {
        Fixture f;
        f.factory.loadCaptureDir = f.dir.path();
        f.factory.script = replayNamed("stream-load-feature",
            "expect hello\nsend {\"type\":\"hello\",\"protocol\":2,\"backends\":[\"cpu\"],\"features\":[\"stream\"]}\n"
            "expect load\nsend {\"type\":\"loaded\",\"backend\":\"cpu\",\"loadMs\":0,\"streamLoadMs\":4}\nexpect open\n"
            "send {\"type\":\"stream\",\"jobId\":1,\"utt\":0,\"b16k\":0,\"upto16k\":8000,\"text\":\"hello\"}\n"
            "send {\"type\":\"stream\",\"jobId\":1,\"utt\":0,\"b16k\":0,\"upto16k\":16000,\"text\":\"hello world\"}\n");
        const auto diagnostics = runnerProgressDiagnostics(&f.runner);
        LiveConfig config; config.partialIntervalMs = 0; f.runner.setLiveConfig(config);
        f.runner.submit(1, f.video, f.wav, makeStreamRequest(), {}, true);
        f.runner.notifyCommitted(1, f.total);
        QTRY_COMPARE_WITH_TIMEOUT(diagnostics->streamN.load(), uint64_t(2), 5000);
        const auto request = capturedLoadRequest(f.factory.loadPath(0));
        QVERIFY(request.contains("stream"));
        const auto streamObj = request["stream"].toObject();
        QCOMPARE(streamObj["engineId"].toString(), QString("sherpa-onnx"));
        QCOMPARE(streamObj["modelId"].toString(), QString("stream-test"));
        QCOMPARE(streamObj["kind"].toString(), QString("zipformer2-ctc"));
        QCOMPARE(f.failed.size(), 0);
        QCOMPARE(detail::runnerStreamFallbackReason(&f.runner, 1), std::string{});
    }
    void stream_loaded_fallback_reason() {
        Fixture f;
        f.factory.script = replayNamed("stream-loaded-fallback",
            "expect hello\nsend {\"type\":\"hello\",\"protocol\":2,\"backends\":[\"cpu\"],\"features\":[\"stream\"]}\n"
            "expect load\nsend {\"type\":\"loaded\",\"backend\":\"cpu\",\"loadMs\":0,\"streamFallbackReason\":\"load\"}\nexpect open\n"
            "send {\"type\":\"stream\",\"jobId\":1,\"utt\":0,\"b16k\":0,\"upto16k\":8000,\"text\":\"ignored\"}\n"
            "send {\"type\":\"progress\",\"jobId\":1,\"done16k\":8000,\"decodeMsTotal\":10}\n");
        const auto diagnostics = runnerProgressDiagnostics(&f.runner);
        LiveConfig config; config.partialIntervalMs = 0; f.runner.setLiveConfig(config);
        f.runner.submit(1, f.video, f.wav, makeStreamRequest(), {}, true);
        f.runner.notifyCommitted(1, f.total);
        QTRY_COMPARE_WITH_TIMEOUT(diagnostics->job.load(), uint64_t(1), 5000);
        QCOMPARE(diagnostics->streamN.load(), uint64_t(0));
        QCOMPARE(detail::runnerStreamFallbackReason(&f.runner, 1), std::string("load"));
        QCOMPARE(f.failed.size(), 0);
        QCOMPARE(f.factory.launches, 1);
    }
    void stream_fault_disables() {
        LogCapture log; Fixture f;
        f.factory.script = replayNamed("stream-fault-disables",
            "expect hello\nsend {\"type\":\"hello\",\"protocol\":2,\"backends\":[\"cpu\"],\"features\":[\"stream\"]}\n"
            "expect load\nsend {\"type\":\"loaded\",\"backend\":\"cpu\",\"loadMs\":0,\"streamLoadMs\":0}\nexpect open\n"
            "send {\"type\":\"stream\",\"jobId\":1,\"utt\":0,\"b16k\":0,\"upto16k\":8000,\"text\":\"first\"}\n"
            "send {\"type\":\"stream\",\"jobId\":1,\"utt\":0,\"b16k\":0,\"upto16k\":8000,\"fault\":\"decoder failure\"}\n"
            "send {\"type\":\"stream\",\"jobId\":1,\"utt\":1,\"b16k\":8000,\"upto16k\":16000,\"text\":\"ignored\"}\n"
            "send {\"type\":\"progress\",\"jobId\":1,\"done16k\":16000,\"decodeMsTotal\":10}\n");
        const auto diagnostics = runnerProgressDiagnostics(&f.runner);
        LiveConfig config; config.partialIntervalMs = 0; f.runner.setLiveConfig(config);
        f.runner.submit(1, f.video, f.wav, makeStreamRequest(), {}, true);
        f.runner.notifyCommitted(1, f.total);
        QTRY_COMPARE_WITH_TIMEOUT(diagnostics->job.load(), uint64_t(1), 5000);
        QCOMPARE(diagnostics->streamN.load(), uint64_t(1));
        QCOMPARE(log.count("[SubDiag:stream] fault"), 1);
        QCOMPARE(detail::runnerStreamFallbackReason(&f.runner, 1), std::string("fault"));
        QCOMPARE(f.failed.size(), 0);
        QCOMPARE(f.factory.launches, 1);
    }
    void stream_d5_stuck_restart() {
        LogCapture log; Fixture f;
        f.factory.loadCaptureDir = f.dir.path();
        const auto s0 = replayNamed("stream-d5-0",
            "expect hello\nsend {\"type\":\"hello\",\"protocol\":2,\"backends\":[\"cpu\"],\"features\":[\"stream\"]}\n"
            "hb 50\nexpect load\nsend {\"type\":\"loaded\",\"backend\":\"cpu\",\"loadMs\":0,\"streamLoadMs\":0}\nexpect open\n"
            "send {\"type\":\"busy\",\"jobId\":1,\"kind\":\"final\",\"b16k\":0,\"e16k\":16000}\n"
            "send {\"type\":\"stream\",\"jobId\":1,\"utt\":0,\"b16k\":0,\"upto16k\":16000,\"text\":\"stuck\"}\n"
            "send {\"type\":\"progress\",\"jobId\":1,\"done16k\":200000,\"decodeMsTotal\":10}\n");
        const auto s1 = replayNamed("stream-d5-1",
            "expect hello\nsend {\"type\":\"hello\",\"protocol\":2,\"backends\":[\"cpu\"],\"features\":[\"stream\"]}\n"
            "hb 50\nexpect load\nsend {\"type\":\"loaded\",\"backend\":\"cpu\",\"loadMs\":0}\nexpect open\n"
            "send {\"type\":\"busy\",\"jobId\":1,\"kind\":\"final\",\"b16k\":0,\"e16k\":16000}\n"
            "expect append\ncrash\n");
        const auto s2 = replayNamed("stream-d5-2",
            "expect hello\nsend {\"type\":\"hello\",\"protocol\":2,\"backends\":[\"cpu\"],\"features\":[\"stream\"]}\n"
            "hb 50\nexpect load\nsend {\"type\":\"loaded\",\"backend\":\"cpu\",\"loadMs\":0}\nexpect open\n");
        f.factory.scriptForLaunch = [=](int launch) { return launch == 0 ? s0 : launch == 1 ? s1 : s2; };
        const auto diagnostics = runnerProgressDiagnostics(&f.runner);
        LiveConfig config; config.partialIntervalMs = 0; f.runner.setLiveConfig(config);
        f.runner.submit(1, f.video, f.wav, makeStreamRequest(), {}, true);
        f.runner.notifyCommitted(1, 16000);
        QTRY_COMPARE_WITH_TIMEOUT(diagnostics->streamN.load(), uint64_t(1), 5000);
        // Push committed > 10 s (184000 samples = 11.5 s) past streamUpto while hb continues.
        f.runner.notifyCommitted(1, 200000);
        QTRY_VERIFY_WITH_TIMEOUT(f.factory.launches == 2 && !read(f.factory.loadPath(1)).isEmpty()
                                 && f.factory.lastBusy.size() >= 2 && f.factory.lastBusy[1].first == 0, 5000);
        QCOMPARE(f.factory.launches, 2);
        QVERIFY(capturedLoadRequest(f.factory.loadPath(0)).contains("stream"));
        QVERIFY(!capturedLoadRequest(f.factory.loadPath(1)).contains("stream"));
        QCOMPARE(diagnostics->streamKills.load(), uint64_t(1));
        QVERIFY(diagnostics->streamLagMaxSec.load() > 10.0);
        QCOMPARE(f.restarts.size(), 0);
        QVERIFY(!f.hasError(611));
        QCOMPARE(detail::runnerStreamFallbackReason(&f.runner, 1), std::string("kill"));
        QCOMPARE(log.count("[SubDiag:stream] kill"), 1);

        // Now trigger a real crash on the same [0, 16000) interval in the second host:
        // because the stuck-kill did not call watchdog.onExit, this single real crash must not poison.
        f.runner.notifyCommitted(1, 200100);
        QTRY_VERIFY_WITH_TIMEOUT(f.factory.launches == 3 && !read(f.factory.loadPath(2)).isEmpty(), 5000);
        QCOMPARE(f.restarts.size(), 1);
        QCOMPARE(f.restarts[0][0].toInt(), 1);
        QVERIFY(!f.hasError(611));
        QCOMPARE(diagnostics->streamKills.load(), uint64_t(1));
        QVERIFY(!capturedLoadRequest(f.factory.loadPath(2)).contains("stream"));
        QCOMPARE(detail::runnerStreamFallbackReason(&f.runner, 1), std::string("kill"));
    }
    void stream_f8_no_stream() {
        for (bool oldHost : {false, true}) {
            LogCapture log; Fixture fixture;
            fixture.factory.loadCaptureDir = fixture.dir.path();
            const auto hello = oldHost ? QByteArray("expect hello\nreply-hello\n") : f8Hello;
            fixture.factory.script = replay(hello + f8PlainLoad + f8Progress);
            const auto diagnostics = runnerProgressDiagnostics(&fixture.runner);
            if (oldHost) fixture.runner.submit(1, fixture.video, fixture.wav, makeStreamRequest(), {}, true);
            else fixture.submitLive(0);
            QTRY_COMPARE_WITH_TIMEOUT(diagnostics->job.load(), uint64_t(1), 5000);
            const auto request = capturedLoadRequest(fixture.factory.loadPath(0));
            QVERIFY(!request.isEmpty() && !request.contains("stream"));
            QCOMPARE(detail::runnerStreamFallbackReason(&fixture.runner, 1), oldHost ? std::string("features") : std::string{});
            fixture.runner.notifyCommitted(1, 200000);
            QSignalSpy reports(&fixture.runner, &SubtitleJobRunner::stateChanged);
            QTRY_VERIFY_WITH_TIMEOUT(reports.size() >= 6, 5000);
            QCOMPARE(log.count("[SubDiag:streamF8]"), 0);
            QCOMPARE(log.count("[SubDiag:streamF8Trail]"), 0);
            QCOMPARE(diagnostics->streamKills.load(), uint64_t(0));
            QCOMPARE(fixture.factory.launches, 1);
        }
    }
    void stream_f8_stuck_restart() {
        LogCapture log; Fixture fixture;
        fixture.factory.loadCaptureDir = fixture.dir.path();
        const QByteArray busy = "send {\"type\":\"busy\",\"jobId\":1,\"kind\":\"final\",\"b16k\":0,\"e16k\":16000}\n";
        const auto first = replayNamed("f8-stuck", f8StreamOpen + busy + f8Stuck + f8Progress);
        const auto second = replayNamed("f8-crash", f8Hello + f8PlainLoad + busy + "expect append\ncrash\n");
        const auto third = replayNamed("f8-recover", f8Hello + f8PlainLoad);
        fixture.factory.scriptForLaunch = [=](int launch) { return launch == 0 ? first : launch == 1 ? second : third; };
        const auto diagnostics = runnerProgressDiagnostics(&fixture.runner);
        LiveConfig config; config.partialIntervalMs = 0; fixture.runner.setLiveConfig(config);
        fixture.runner.submit(1, fixture.video, fixture.wav, makeStreamRequest(), {}, true);
        fixture.runner.notifyCommitted(1, 16000);
        QTRY_COMPARE_WITH_TIMEOUT(diagnostics->streamN.load(), uint64_t(1), 5000);
        QSignalSpy reports(&fixture.runner, &SubtitleJobRunner::stateChanged);
        QTRY_VERIFY_WITH_TIMEOUT(reports.size() >= 18, 5000);
        fixture.runner.notifyCommitted(1, 200000);
        QTRY_VERIFY_WITH_TIMEOUT(fixture.factory.launches == 2 && !read(fixture.factory.loadPath(1)).isEmpty()
                                 && fixture.factory.lastBusy.size() >= 2 && fixture.factory.lastBusy[1].first == 0, 5000);
        QCOMPARE(fixture.factory.launches, 2);
        QVERIFY(capturedLoadRequest(fixture.factory.loadPath(0)).contains("stream"));
        QVERIFY(!capturedLoadRequest(fixture.factory.loadPath(1)).contains("stream"));
        QCOMPARE(diagnostics->streamKills.load(), uint64_t(1));
        QVERIFY(diagnostics->streamLagMaxSec.load() > 10.0);
        QCOMPARE(fixture.restarts.size(), 0);
        QVERIFY(!fixture.hasError(611));
        QCOMPARE(detail::runnerStreamFallbackReason(&fixture.runner, 1), std::string("kill"));
        QCOMPARE(log.count("[SubDiag:stream] kill"), 1);

        fixture.runner.notifyCommitted(1, 200100);
        QTRY_VERIFY_WITH_TIMEOUT(fixture.factory.launches == 3 && !read(fixture.factory.loadPath(2)).isEmpty(), 5000);
        QCOMPARE(fixture.restarts.size(), 1);
        QCOMPARE(fixture.restarts[0][0].toInt(), 1);
        QVERIFY(!fixture.hasError(611));
        QCOMPARE(diagnostics->streamKills.load(), uint64_t(1));
        QVERIFY(!capturedLoadRequest(fixture.factory.loadPath(2)).contains("stream"));
        QCOMPARE(detail::runnerStreamFallbackReason(&fixture.runner, 1), std::string("kill"));

        const auto events = log.captured.filter("[SubDiag:streamF8]");
        const auto trails = log.captured.filter("[SubDiag:streamF8Trail]");
        QCOMPARE(events.size(), 1);
        QCOMPARE(trails.size(), 1);
        const auto original = log.captured.filter("[SubDiag:stream] kill").first();
        QVERIFY(log.captured.indexOf(events.first()) < log.captured.indexOf(original));
        QVERIFY(log.captured.indexOf(trails.first()) < log.captured.indexOf(original));
        const auto fields = f8Fields(events.first());
        QCOMPARE(fields["event"], QString("kill"));
        QCOMPARE(fields["job"], QString("1"));
        QCOMPARE(fields["gen"], QString("1"));
        QCOMPARE(fields["level"], QString("0"));
        QCOMPARE(fields["lag"], QString("11.500"));
        QVERIFY(fields.contains("why") && fields["why"].isEmpty());
        QCOMPARE(fields["bandMs"], QString("0"));
        QCOMPARE(fields["overStreak"], QString("1"));
        QCOMPARE(fields["upto"], QString("16000"));
        QCOMPARE(fields["committed"], QString("200000"));
        QCOMPARE(fields["dUpto"], QString("0"));
        QCOMPARE(fields["dCommitted"], QString("184000"));
        QVERIFY(fields["utcMs"].toLongLong() > 0);
        QVERIFY(fields.contains("sinceAdvanceMs") && fields.contains("tickGapMs"));
        QVERIFY(fields["sinceAdvanceMs"].toLongLong() >= fields["tickGapMs"].toLongLong());
        QCOMPARE(fields["verdict"], QString("ok"));
        QCOMPARE(fields["f8"], QString("1"));
        QCOMPARE(fields["cand"], QString("stalled"));
        QVERIFY(trails.first().startsWith("[SubDiag:streamF8Trail] job=1 gen=1 samples=["));
        const auto samples = QJsonDocument::fromJson(trails.first().section(" samples=", 1).toUtf8()).array();
        QCOMPARE(samples.size(), 16);
        qint64 previous = samples.first().toObject()["dt"].toInteger();
        for (const auto &entry : samples) {
            const auto sample = entry.toObject();
            const auto delta = sample["dt"].toInteger();
            QVERIFY(previous <= delta && delta <= 0);
            previous = delta;
            QCOMPARE(sample["u"].toInteger(), 16000);
            QCOMPARE(sample["ok"].toInt(), 1);
            QCOMPARE(sample["lv"].toInt(), 0);
            QCOMPARE(sample["g"].toInteger(), fields["gen"].toLongLong());
        }
        const auto last = samples.last().toObject();
        QCOMPARE(last["dt"].toInteger(), 0);
        QCOMPARE(last["v"].toInt(), 1);
        QCOMPARE(last["c"].toInteger(), 200000);
        QVERIFY(last["lag"].toDouble() > 10.0);
    }
    void stream_f8_progress() {
        LogCapture log; Fixture fixture;
        const auto diagnostics = runnerProgressDiagnostics(&fixture.runner);
        startF8Band(fixture, "expect append\nsend {\"type\":\"stream\",\"jobId\":1,\"utt\":0,\"b16k\":0,\"upto16k\":32000,\"text\":\"moving\"}\n");
        QTRY_VERIFY_WITH_TIMEOUT(log.count("[SubDiag:streamF8] event=over") >= 1, 5000);
        auto *poll = runnerPoll(fixture.runner);
        QVERIFY(poll);
        poll->stop();
        fixture.runner.notifyCommitted(1, 200000);
        QTRY_COMPARE_WITH_TIMEOUT(diagnostics->streamN.load(), uint64_t(2), 5000);
        poll->start();
        QTRY_COMPARE_WITH_TIMEOUT(fixture.factory.launches, 2, 5000);
        QCOMPARE(diagnostics->streamKills.load(), uint64_t(1));
        QCOMPARE(log.count("[SubDiag:stream] kill"), 1);
        QCOMPARE(log.count("[SubDiag:streamF8Trail]"), 1);
        const auto kills = log.captured.filter("[SubDiag:streamF8] event=kill");
        QCOMPARE(kills.size(), 1);
        const auto fields = f8Fields(kills.first());
        QCOMPARE(fields["lag"], QString("10.500"));
        QCOMPARE(fields["dUpto"], QString("16000"));
        QCOMPARE(fields["dCommitted"], QString("104000"));
        QCOMPARE(fields["f8"], QString("1"));
        QCOMPARE(fields["cand"], QString("progress"));
    }
    void stream_f8_band() {
        LogCapture log; Fixture fixture;
        startF8Band(fixture, "expect append\nsend {\"type\":\"stream\",\"jobId\":1,\"utt\":0,\"b16k\":0,\"upto16k\":64000,\"text\":\"catch up\"}\n");
        QTRY_VERIFY_WITH_TIMEOUT(log.count("[SubDiag:streamF8] event=over") >= 3, 5000);
        fixture.runner.notifyCommitted(1, 112000);
        QTRY_COMPARE_WITH_TIMEOUT(log.count("[SubDiag:streamF8] event=end"), 1, 5000);
        const auto events = log.captured.filter("[SubDiag:streamF8]");
        qint64 previous = -1;
        for (const auto &line : events) {
            const auto fields = f8Fields(line);
            const auto bandMs = fields["bandMs"].toLongLong();
            QCOMPARE(bandMs, previous < 0 ? 0 : previous + fields["tickGapMs"].toLongLong());
            QVERIFY(bandMs >= previous);
            previous = bandMs;
            QCOMPARE(fields["overStreak"], QString("0"));
            QCOMPARE(fields["f8"], QString("0"));
            QCOMPARE(fields["cand"], QString("na"));
            if (fields["event"] == "over") {
                const auto lag = fields["lag"].toDouble();
                QVERIFY(lag > 3.0 && lag <= 10.0);
            }
        }
        const auto end = f8Fields(events.last());
        QCOMPARE(end["event"], QString("end"));
        QCOMPARE(end["lag"], QString("3.000"));
        QCOMPARE(end["dUpto"], QString("48000"));
        QCOMPARE(log.count("[SubDiag:streamF8Trail]"), 0);
        QCOMPARE(fixture.factory.launches, 1);
    }
    void stream_f8_band_reset() {
        LogCapture log; Fixture fixture;
        const auto diagnostics = runnerProgressDiagnostics(&fixture.runner);
        startF8Band(fixture);
        QTRY_VERIFY_WITH_TIMEOUT(log.count("[SubDiag:streamF8] event=over") >= 1, 5000);
        fixture.runner.onPauseSplice(1);
        QTRY_COMPARE_WITH_TIMEOUT(log.count("[SubDiag:streamF8] event=end"), 1, 5000);
        const auto paused = f8Fields(log.captured.filter("[SubDiag:streamF8] event=end").first());
        QCOMPARE(paused["lag"], QString("none"));
        QCOMPARE(paused["why"], QString("paused"));

        fixture.runner.notifyCommitted(1, 128000);
        fixture.runner.notifyCommitted(1, 176000);
        QTRY_VERIFY_WITH_TIMEOUT(!log.captured.filter("[SubDiag:streamF8] event=over").filter(" upto=96000 ").isEmpty(), 5000);
        const auto resumed = f8Fields(log.captured.filter("[SubDiag:streamF8] event=over").filter(" upto=96000 ").first());
        QCOMPARE(resumed["bandMs"], QString("0"));
        QVERIFY(resumed["sinceAdvanceMs"].toLongLong() >= paused["sinceAdvanceMs"].toLongLong());

        fixture.factory.scriptForLaunch = {};
        fixture.factory.script = replayNamed("f8-reload", f8StreamOpen + f8Stuck + f8Progress +
            "expect append\nexpect append\nsend {\"type\":\"stream\",\"jobId\":1,\"utt\":0,\"b16k\":0,\"upto16k\":16000,\"fault\":\"offline\"}\n");
        LiveConfig reload; reload.maxSegmentMs = 8000; reload.partialIntervalMs = 0; reload.appendThrottleMs = 0;
        fixture.runner.setLiveConfig(reload);
        QTRY_COMPARE_WITH_TIMEOUT(log.count("[SubDiag:streamF8] event=end"), 2, 5000);
        const auto changed = f8Fields(log.captured.filter("[SubDiag:streamF8] event=end").last());
        QCOMPARE(changed["gen"], QString("2"));
        QCOMPARE(changed["dUpto"], QString("-1"));
        QCOMPARE(changed["dCommitted"], QString("-1"));
        QCOMPARE(changed["sinceAdvanceMs"], QString("-1"));
        QCOMPARE(changed["overStreak"], QString("0"));

        QTRY_COMPARE_WITH_TIMEOUT(diagnostics->streamN.load(), uint64_t(2), 5000);
        fixture.runner.notifyCommitted(1, 224000);
        QTRY_VERIFY_WITH_TIMEOUT(!log.captured.filter("[SubDiag:streamF8] event=over").filter(" gen=2 ").isEmpty(), 5000);
        const auto reopened = f8Fields(log.captured.filter("[SubDiag:streamF8] event=over").last());
        QCOMPARE(reopened["upto"], QString("144000"));
        QCOMPARE(reopened["sinceAdvanceMs"], QString("-1"));
        fixture.runner.notifyCommitted(1, 224100);
        QTRY_COMPARE_WITH_TIMEOUT(log.count("[SubDiag:stream] fault"), 1, 5000);
        QSignalSpy reports(&fixture.runner, &SubtitleJobRunner::stateChanged);
        QTRY_VERIFY_WITH_TIMEOUT(reports.size() >= 3, 5000);
        const auto fault = log.captured.filter("[SubDiag:stream] fault").first();
        QVERIFY(log.captured.mid(log.captured.indexOf(fault)).filter("[SubDiag:streamF8]").isEmpty());
        QCOMPARE(log.count("[SubDiag:streamF8Trail]"), 0);
    }
    void stream_f8_cap() {
        LogCapture log; Fixture fixture;
        startF8Band(fixture);
        QTRY_VERIFY_WITH_TIMEOUT(log.count("[SubDiag:streamF8] event=over") >= 1, 5000);
        auto *poll = runnerPoll(fixture.runner);
        QVERIFY(poll);
        for (int tick = 0; tick < 620; ++tick)
            QVERIFY(QMetaObject::invokeMethod(poll, "timeout", Qt::DirectConnection));
        fixture.runner.notifyCommitted(1, 200000);
        QVERIFY(QMetaObject::invokeMethod(poll, "timeout", Qt::DirectConnection));
        const auto events = log.captured.filter("[SubDiag:streamF8]");
        QCOMPARE(events.size(), 602);
        QCOMPARE(events.filter("event=over").size(), 600);
        QCOMPARE(events.filter("event=capped").size(), 1);
        QCOMPARE(events.filter("event=kill").size(), 1);
        const auto capped = f8Fields(events[600]);
        QCOMPARE(capped["event"], QString("capped"));
        QCOMPARE(capped["job"], QString("1"));
        QCOMPARE(capped["gen"], QString("1"));
        QCOMPARE(capped["lag"], QString("5.000"));
        QVERIFY(capped.contains("why") && capped["why"].isEmpty());
        const auto kill = f8Fields(events.last());
        QCOMPARE(kill["event"], QString("kill"));
        QCOMPARE(kill["f8"], QString("1"));
        QCOMPARE(kill["dUpto"], QString("0"));
        QCOMPARE(kill["dCommitted"], QString("104000"));
        const auto trails = log.captured.filter("[SubDiag:streamF8Trail]");
        QCOMPARE(trails.size(), 1);
        const auto trailIndex = log.captured.indexOf(trails.first());
        QCOMPARE(trailIndex, log.captured.indexOf(events.last()) + 1);
        const auto samples = QJsonDocument::fromJson(trails.first().section(" samples=", 1).toUtf8()).array();
        QCOMPARE(samples.size(), 16);
        for (const auto &entry : samples) QVERIFY(entry.toObject()["g"].isDouble());
        QCOMPARE(samples.last().toObject()["g"].toInteger(), kill["gen"].toLongLong());
        QCOMPARE(samples.last().toObject()["c"].toInteger(), 200000);
        QCOMPARE(log.count("[SubDiag:stream] fallback"), 1);
        QCOMPARE(log.count("[SubDiag:stream] kill"), 1);
        const auto fallback = log.captured.indexOf(log.captured.filter("[SubDiag:stream] fallback").first());
        QVERIFY(trailIndex < fallback && fallback < log.captured.indexOf(log.captured.filter("[SubDiag:stream] kill").first()));
        QCOMPARE(runnerProgressDiagnostics(&fixture.runner)->streamKills.load(), uint64_t(1));
        QCOMPARE(fixture.factory.launches, 2);
    }
    void stream_d6_oom() {
        Fixture f;
        f.factory.loadCaptureDir = f.dir.path();
        const auto s0 = replayNamed("stream-d6-oom-0",
            "expect hello\nsend {\"type\":\"hello\",\"protocol\":2,\"backends\":[\"cpu\"],\"features\":[\"stream\"]}\n"
            "expect load\nsend {\"type\":\"loaded\",\"backend\":\"cpu\",\"loadMs\":0,\"streamLoadMs\":0}\nexpect open\n"
            "send {\"type\":\"stream\",\"jobId\":1,\"utt\":0,\"b16k\":0,\"upto16k\":8000,\"text\":\"hi\"}\n"
            "exit 137\n");
        const auto s1 = replayNamed("stream-d6-oom-1",
            "expect hello\nsend {\"type\":\"hello\",\"protocol\":2,\"backends\":[\"cpu\"],\"features\":[\"stream\"]}\n"
            "expect load\nsend {\"type\":\"loaded\",\"backend\":\"cpu\",\"loadMs\":0}\nexpect open\n");
        f.factory.scriptForLaunch = [=](int launch) { return launch == 0 ? s0 : s1; };
        LiveConfig config; config.partialIntervalMs = 0; f.runner.setLiveConfig(config);
        f.runner.submit(1, f.video, f.wav, makeStreamRequest(), {}, true);
        f.runner.notifyCommitted(1, f.total);
        QTRY_VERIFY_WITH_TIMEOUT(f.factory.launches == 2 && !read(f.factory.loadPath(1)).isEmpty(), 5000);
        QVERIFY(capturedLoadRequest(f.factory.loadPath(0)).contains("stream"));
        QVERIFY(!capturedLoadRequest(f.factory.loadPath(1)).contains("stream"));
        bool level1Oom = false;
        for (const auto &args : f.levels)
            if (args[1].toInt() == 1 && args[2].toString() == "oom") level1Oom = true;
        QVERIFY(level1Oom);
        QCOMPARE(detail::runnerStreamFallbackReason(&f.runner, 1), std::string("oom"));
        QCOMPARE(f.restarts.size(), 1);
        QCOMPARE(f.failed.size(), 0);
    }
    void stream_loaded_fallback_all_reasons() {
        // T22: every host-side loaded.streamFallbackReason (interface-contract §4) reaches the
        // diagnostics unchanged, disables the stream for the Job and keeps the job on the baseline.
        for (const char *reason : {"kind", "engine", "missing", "oom", "load"}) {
            Fixture f;
            f.factory.loadCaptureDir = f.dir.path();
            const auto s0 = replayNamed(QString("stream-fallback-%1-0").arg(reason),
                "expect hello\nsend {\"type\":\"hello\",\"protocol\":2,\"backends\":[\"cpu\"],\"features\":[\"stream\"]}\n"
                "expect load\nsend {\"type\":\"loaded\",\"backend\":\"cpu\",\"loadMs\":0,\"streamFallbackReason\":\""
                + QByteArray(reason) + "\"}\nexpect open\n"
                "send {\"type\":\"stream\",\"jobId\":1,\"utt\":0,\"b16k\":0,\"upto16k\":8000,\"text\":\"ignored\"}\n"
                "crash\n");
            const auto s1 = replayNamed(QString("stream-fallback-%1-1").arg(reason),
                "expect hello\nsend {\"type\":\"hello\",\"protocol\":2,\"backends\":[\"cpu\"],\"features\":[\"stream\"]}\n"
                "expect load\nsend {\"type\":\"loaded\",\"backend\":\"cpu\",\"loadMs\":0}\nexpect open\n");
            f.factory.scriptForLaunch = [=](int launch) { return launch == 0 ? s0 : s1; };
            const auto diagnostics = runnerProgressDiagnostics(&f.runner);
            LiveConfig config; config.partialIntervalMs = 0; f.runner.setLiveConfig(config);
            f.runner.submit(1, f.video, f.wav, makeStreamRequest(), {}, true);
            f.runner.notifyCommitted(1, f.total);
            QTRY_VERIFY_WITH_TIMEOUT(f.factory.launches == 2 && !read(f.factory.loadPath(1)).isEmpty(), 5000);
            QVERIFY(capturedLoadRequest(f.factory.loadPath(0)).contains("stream"));
            QVERIFY(!capturedLoadRequest(f.factory.loadPath(1)).contains("stream"));   // Job-level streamDisabled
            QCOMPARE(diagnostics->streamN.load(), uint64_t(0));
            QCOMPARE(detail::runnerStreamFallbackReason(&f.runner, 1), std::string(reason));   // first cause wins
            QCOMPARE(f.failed.size(), 0);
        }
    }
    void stream_f9_crash_disables() {
        // T22 (O15 F9): a real host crash while the stream channel is active disables the stream for
        // the Job (reason "crash"); the crash itself still counts as a restart like the baseline.
        Fixture f;
        f.factory.loadCaptureDir = f.dir.path();
        const auto s0 = replayNamed("stream-f9-0",
            "expect hello\nsend {\"type\":\"hello\",\"protocol\":2,\"backends\":[\"cpu\"],\"features\":[\"stream\"]}\n"
            "expect load\nsend {\"type\":\"loaded\",\"backend\":\"cpu\",\"loadMs\":0,\"streamLoadMs\":0}\nexpect open\n"
            "send {\"type\":\"stream\",\"jobId\":1,\"utt\":0,\"b16k\":0,\"upto16k\":8000,\"text\":\"hi\"}\n"
            "crash\n");
        const auto s1 = replayNamed("stream-f9-1",
            "expect hello\nsend {\"type\":\"hello\",\"protocol\":2,\"backends\":[\"cpu\"],\"features\":[\"stream\"]}\n"
            "expect load\nsend {\"type\":\"loaded\",\"backend\":\"cpu\",\"loadMs\":0}\nexpect open\n");
        f.factory.scriptForLaunch = [=](int launch) { return launch == 0 ? s0 : s1; };
        LiveConfig config; config.partialIntervalMs = 0; f.runner.setLiveConfig(config);
        f.runner.submit(1, f.video, f.wav, makeStreamRequest(), {}, true);
        f.runner.notifyCommitted(1, f.total);
        QTRY_VERIFY_WITH_TIMEOUT(f.factory.launches == 2 && !read(f.factory.loadPath(1)).isEmpty(), 5000);
        QVERIFY(capturedLoadRequest(f.factory.loadPath(0)).contains("stream"));
        QVERIFY(!capturedLoadRequest(f.factory.loadPath(1)).contains("stream"));
        QCOMPARE(detail::runnerStreamFallbackReason(&f.runner, 1), std::string("crash"));
        QCOMPARE(f.restarts.size(), 1);
        for (const auto &args : f.levels) QVERIFY(args[2].toString() != "oom");
        QCOMPARE(f.failed.size(), 0);
    }
    void stream_f16_finishing_no_stream() {
        // T22 (O15 F16): a host relaunched while the Job is finishing never gets request.stream, even
        // when it supports the stream feature and the Job has not set streamDisabled.
        Fixture f;
        f.factory.loadCaptureDir = f.dir.path();
        const auto s0 = replayNamed("stream-f16-0",   // old host: no "stream" feature -> no stream, not disabled
            "expect hello\nsend {\"type\":\"hello\",\"protocol\":2,\"backends\":[\"cpu\"]}\n"
            "expect load\nsend {\"type\":\"loaded\",\"backend\":\"cpu\",\"loadMs\":0}\nexpect open\n"
            "expect finish\ncrash\n");
        const auto s1 = replayNamed("stream-f16-1",
            "expect hello\nsend {\"type\":\"hello\",\"protocol\":2,\"backends\":[\"cpu\"],\"features\":[\"stream\"]}\n"
            "expect load\nsend {\"type\":\"loaded\",\"backend\":\"cpu\",\"loadMs\":0}\nexpect open\n");
        f.factory.scriptForLaunch = [=](int launch) { return launch == 0 ? s0 : s1; };
        LiveConfig config; config.partialIntervalMs = 0; f.runner.setLiveConfig(config);
        f.runner.submit(1, f.video, f.wav, makeStreamRequest(), {}, true);
        f.runner.notifyCommitted(1, f.total);
        QTRY_VERIFY_WITH_TIMEOUT(!read(f.factory.loadPath(0)).isEmpty(), 5000);
        QVERIFY(!capturedLoadRequest(f.factory.loadPath(0)).contains("stream"));
        QCOMPARE(detail::runnerStreamFallbackReason(&f.runner, 1), std::string("features"));
        f.finish();
        QTRY_VERIFY_WITH_TIMEOUT(f.factory.launches == 2 && !read(f.factory.loadPath(1)).isEmpty(), 5000);
        QVERIFY(!capturedLoadRequest(f.factory.loadPath(1)).contains("stream"));
        QCOMPARE(detail::runnerStreamFallbackReason(&f.runner, 1), std::string("features"));
    }
    void stream_d6_reload_keeps_disabled() {
        Fixture f;
        f.factory.loadCaptureDir = f.dir.path();
        const auto s0 = replayNamed("stream-d6-reload-0",
            "expect hello\nsend {\"type\":\"hello\",\"protocol\":2,\"backends\":[\"cpu\"],\"features\":[\"stream\"]}\n"
            "expect load\nsend {\"type\":\"loaded\",\"backend\":\"cpu\",\"loadMs\":0,\"streamFallbackReason\":\"load\"}\nexpect open\n");
        const auto s1 = replayNamed("stream-d6-reload-1",
            "expect hello\nsend {\"type\":\"hello\",\"protocol\":2,\"backends\":[\"cpu\"],\"features\":[\"stream\"]}\n"
            "expect load\nsend {\"type\":\"loaded\",\"backend\":\"cpu\",\"loadMs\":0}\nexpect open\n");
        f.factory.scriptForLaunch = [=](int launch) { return launch == 0 ? s0 : s1; };
        LiveConfig config; config.partialIntervalMs = 0; config.maxSegmentMs = 10000;
        f.runner.setLiveConfig(config);
        f.runner.submit(1, f.video, f.wav, makeStreamRequest(), {}, true);
        f.runner.notifyCommitted(1, f.total);
        QTRY_VERIFY_WITH_TIMEOUT(!f.levels.isEmpty() && !read(f.factory.loadPath(0)).isEmpty(), 5000);
        QVERIFY(capturedLoadRequest(f.factory.loadPath(0)).contains("stream"));
        QCOMPARE(detail::runnerStreamFallbackReason(&f.runner, 1), std::string("load"));

        config.maxSegmentMs = 8000;
        f.runner.setLiveConfig(config);
        QTRY_VERIFY_WITH_TIMEOUT(f.factory.launches == 2 && !read(f.factory.loadPath(1)).isEmpty(), 5000);
        QVERIFY(!capturedLoadRequest(f.factory.loadPath(1)).contains("stream"));
        QCOMPARE(detail::runnerStreamFallbackReason(&f.runner, 1), std::string("load"));
        QCOMPARE(f.failed.size(), 0);
    }
    void stream_d6_stale_provider() {
        serviceSettings();
        const auto capturePath = settingsDir.filePath("stale-provider.load.json");
        {
            QSettings cfg(settingsPath, QSettings::IniFormat);
            cfg.setValue("asr/mode", "live");
            cfg.setValue("asr/engineId", "sherpa-onnx");
            cfg.setValue("asr/modelId", "main-model");
            cfg.setValue("asr/language", "zh");
            cfg.sync();
        }
        ScopedEnvironment capture("SUBREC_D_CAPTURE_REQUEST", capturePath.toUtf8());
        ScopedEnvironment feature("SUBREC_D_CAPTURE_STREAM_FEATURE", "1");
        ScopedEnvironment executable("SUBREC_TEST_ASR_EXE", QCoreApplication::applicationFilePath().toUtf8());
        QStringList requestedIds;
        SubtitleService service;
        service.setEngineRequestProvider([&](const QString &id) -> std::optional<EngineRequest> {
            requestedIds << id;
            if (id == "main-model") return makeStreamRequest("zh");
            return std::nullopt;
        });
        auto tap = service.beginRecording(pathOf(settingsDir.filePath("stale.mp4"))); QVERIFY(tap);
        QTRY_VERIFY_WITH_TIMEOUT(!read(capturePath).isEmpty(), 5000);
        QCOMPARE(requestedIds, (QStringList{"main-model", "stream-test"}));
        const auto request = capturedLoadRequest(capturePath);
        QVERIFY(!request.isEmpty());
        QVERIFY(!request.contains("stream"));
        QCOMPARE(service.state(), QString("live"));
        QCOMPARE(service.lastError(), QString{});
        QCOMPARE(serviceDiagnostics(&service).streamFallbackReason, std::string("stale"));
        service.endRecording(false);
        QTRY_COMPARE_WITH_TIMEOUT(service.state(), QString("idle"), 5000);
        service.shutdown(100);
    }
    void stream_model_settings() {
        StreamModelFixture models;
        QVERIFY(models.setup());
        QVERIFY(models.install(models.mainId));
        QVERIFY(models.install(models.streamId));
        checkStreamLoad(models, "default-off", {}, false);
        checkStreamLoad(models, "default-endpoint", models.streamId, true);
        checkStreamLoad(models, "configured-endpoint", models.streamId, true, 875);
        checkStreamLoad(models, "short-endpoint", models.streamId, true, 120);
        checkStreamLoad(models, "english", models.streamId, false, 875, "en");
    }
    void stream_model_missing() {
        StreamModelFixture models;
        QVERIFY(models.setup());
        QVERIFY(models.install(models.mainId));
        checkStreamLoad(models, "not-downloaded", models.streamId, false);
        checkStreamLoad(models, "wrong-role", models.mainId, false);
        const auto source = models.source("decoder.int8.onnx");
        const auto original = read(source);
        QVERIFY(models.write(source, QByteArray(original.size(), '!')));
        QVERIFY(!models.install(models.streamId));
        checkStreamLoad(models, "bad-sha", models.streamId, false);
        QVERIFY(models.write(source, original));
        QVERIFY(models.install(models.streamId));
        QVERIFY(QFile::remove(models.installed("decoder.int8.onnx")));
        checkStreamLoad(models, "missing-component", models.streamId, false);
        QVERIFY(models.install(models.streamId));
        QVERIFY(models.write(models.installed("tokens.txt"), "short"));
        checkStreamLoad(models, "wrong-size", models.streamId, false);
        QVERIFY(models.install(models.streamId));
        const auto store = models.env.root.filePath("license-accepted.json");
        auto licenses = QJsonDocument::fromJson(read(store)).object();
        licenses.remove(models.streamId);
        QVERIFY(models.write(store, QJsonDocument(licenses).toJson()));
        models.manager = models.env.makeManager(models.manifest);
        checkStreamLoad(models, "license-not-accepted", models.streamId, false);
    }
    void stream_model_disabled_restart() {
        StreamModelFixture models;
        QVERIFY(models.setup());
        QVERIFY(models.install(models.mainId));
        QVERIFY(models.install(models.streamId));
        auto request = models.manager->engineRequestFor(models.mainId);
        const auto stream = models.manager->engineRequestFor(models.streamId);
        QVERIFY(request && stream && stream->stream);
        request->stream = stream->stream;

        Fixture fixture;
        fixture.factory.loadCaptureDir = fixture.dir.path();
        fixture.factory.script = replayNamed("stream-missing-restart",
            "expect hello\nsend {\"type\":\"hello\",\"protocol\":2,\"backends\":[\"cpu\"],\"features\":[\"stream\"]}\n"
            "expect load\nsend {\"type\":\"loaded\",\"backend\":\"cpu\",\"loadMs\":0,\"streamFallbackReason\":\"missing\"}\nexpect open\n");
        LiveConfig config;
        fixture.runner.setLiveConfig(config);
        fixture.runner.submit(1, fixture.video, fixture.wav, *request, {}, true);
        fixture.runner.notifyCommitted(1, fixture.total);
        QTRY_COMPARE_WITH_TIMEOUT(detail::runnerStreamFallbackReason(&fixture.runner, 1), std::string("missing"), 5000);
        QVERIFY(capturedLoadRequest(fixture.factory.loadPath(0)).contains("stream"));
        QCOMPARE(models.info()["downloadState"].toString(), QString("ready"));
        config.maxSegmentMs = 8000;
        fixture.runner.setLiveConfig(config);
        QTRY_VERIFY_WITH_TIMEOUT(!read(fixture.factory.loadPath(1)).isEmpty(), 5000);
        const auto reload = capturedLoadRequest(fixture.factory.loadPath(1));
        QCOMPARE(reload["modelId"].toString(), models.mainId);
        QVERIFY(!reload.contains("stream"));
        QCOMPARE(fixture.failed.size(), 0);
    }
    void stream_lag_no_value_when_paused_or_l1() {
        // Part 1: streamLagMaxSec stays 0 during grace and while paused (and after resume grace).
        {
            ScopedEnvironment scale("SUBREC_TEST_ASR_TIME_SCALE", "0.2"); // poll 200 ms, grace 600 ms
            Fixture f;
            f.factory.script = replayNamed("stream-lag-pause",
                "expect hello\nsend {\"type\":\"hello\",\"protocol\":2,\"backends\":[\"cpu\"],\"features\":[\"stream\"]}\n"
                "hb 50\nexpect load\nsend {\"type\":\"loaded\",\"backend\":\"cpu\",\"loadMs\":0,\"streamLoadMs\":0}\nexpect open\n"
                "send {\"type\":\"stream\",\"jobId\":1,\"utt\":0,\"b16k\":0,\"upto16k\":16000,\"text\":\"ok\"}\n"
                "send {\"type\":\"progress\",\"jobId\":1,\"done16k\":200000,\"decodeMsTotal\":10}\n");
            const auto diagnostics = runnerProgressDiagnostics(&f.runner);
            LiveConfig config; config.partialIntervalMs = 0; f.runner.setLiveConfig(config);
            f.runner.submit(1, f.video, f.wav, makeStreamRequest(), {}, true);
            f.runner.notifyCommitted(1, 16000);
            QTRY_COMPARE_WITH_TIMEOUT(diagnostics->streamN.load(), uint64_t(1), 5000);
            // 5 s ahead of streamUpto, still inside 600 ms grace period.
            f.runner.notifyCommitted(1, 96000);
            QTest::qWait(250);
            QCOMPARE(diagnostics->streamLagMaxSec.load(), 0.0);
            // Pause before grace expires; wait past grace while paused.
            f.runner.notifySplice(1, 96000);
            QTest::qWait(500);
            QCOMPARE(diagnostics->streamLagMaxSec.load(), 0.0);
            // Resume resets origin and grace period.
            f.runner.notifyCommitted(1, 100000);
            QTest::qWait(250);
            QCOMPARE(diagnostics->streamLagMaxSec.load(), 0.0);
        }
        // Part 2: streamLagMaxSec stays 0 at L1 even with large committed-streamUpto gap.
        {
            Fixture f; // init() scale 0.02: poll 20 ms, grace 60 ms, l0l1RtfHoldMs 200 ms
            f.factory.script = replayNamed("stream-lag-l1",
                "expect hello\nsend {\"type\":\"hello\",\"protocol\":2,\"backends\":[\"cpu\"],\"features\":[\"stream\"]}\n"
                "hb 50\nexpect load\nsend {\"type\":\"loaded\",\"backend\":\"cpu\",\"loadMs\":0,\"streamLoadMs\":0}\nexpect open\n"
                "send {\"type\":\"stream\",\"jobId\":1,\"utt\":0,\"b16k\":0,\"upto16k\":16000,\"text\":\"ok\"}\n"
                "send {\"type\":\"final\",\"jobId\":1,\"id\":0,\"b16k\":0,\"e16k\":16000,\"text\":\"hi\",\"decodeMs\":700}\n");
            const auto diagnostics = runnerProgressDiagnostics(&f.runner);
            LiveConfig config; config.partialIntervalMs = 0; f.runner.setLiveConfig(config);
            f.runner.submit(1, f.video, f.wav, makeStreamRequest(), {}, true);
            f.runner.notifyCommitted(1, 16000);
            QTRY_VERIFY_WITH_TIMEOUT(f.hasLevel(1), 5000);
            QCOMPARE(diagnostics->streamLagMaxSec.load(), 0.0);
            // Now at L1 while stream is still active/not disabled: large gap must not record streamLag.
            f.runner.notifyCommitted(1, 160000);
            QTest::qWait(200);
            QCOMPARE(diagnostics->streamLagMaxSec.load(), 0.0);
            QCOMPARE(diagnostics->streamKills.load(), uint64_t(0));
            QCOMPARE(detail::runnerStreamFallbackReason(&f.runner, 1), std::string{});
        }
    }
    void live_config() {
        Fixture f(1, 10240); LiveConfig config; config.maxSegmentMs = 320; config.revisableCues = 0; f.submit(true, config); f.finish();
        QTRY_COMPARE(f.finished.size(), 1); QCOMPARE(f.cues(), 2);
        std::vector<Cue> cues; QVERIFY(parseSrt(read(f.srt).toStdString(), cues)); QCOMPARE(cues[0].endMs, int64_t(320)); QCOMPARE(cues[1].beginMs, int64_t(320));
    }
    void restore_live() {
        Fixture f; f.submit(false); QVERIFY(f.hasLevel(3)); QCOMPARE(f.factory.launches, 0);
        f.runner.restoreLive(999); QCOMPARE(f.factory.launches, 0);
        f.runner.restoreLive(1); QVERIFY(f.hasLevel(2)); QTRY_COMPARE(f.cues(f.srt + ".part"), 5);
        const auto count = f.levels.size(); f.runner.restoreLive(1); QCOMPARE(f.levels.size(), count);
        f.finish(); QTRY_COMPARE(f.finished.size(), 1); verifyIntervals(f, 5);
    }
    void fifo_preemption() {
        Fixture f; f.factory.options = [](int) { return "rtf=0.8"; }; f.submit(); f.finish();
        QTRY_VERIFY(f.cues(f.srt + ".part") >= 1);
        EngineRequest request; request.engineId = "fake"; request.vad.minSpeechMs = 64; request.vad.minSilenceMs = 64; request.vad.speechPadMs = 0;
        auto video2 = f.dir.filePath("second.mp4"); f.runner.submit(2, video2, f.wav, request, {}, true);
        f.runner.notifyCommitted(2, f.total); f.runner.finishJob(2, f.total, true);
        QTRY_COMPARE_WITH_TIMEOUT(f.finished.size(), 2, 7000); QCOMPARE(f.finished[0][0].toULongLong(), 2ull); QCOMPARE(f.finished[1][0].toULongLong(), 1ull); verifyIntervals(f, 5);
    }
    void service_end_false() {
        serviceSettings();
        {
            SubtitleService service; auto video = settingsDir.filePath("false.mp4"); auto tap = service.beginRecording(pathOf(video)); QVERIFY(tap);
            QElapsedTimer timer; timer.start(); service.endRecording(false); QVERIFY(timer.elapsed() < 50);
            QTRY_VERIFY(QFileInfo::exists(settingsDir.filePath("false.srt.part")));
            QTRY_COMPARE(service.state(), QString("idle")); service.shutdown(100);
        }
        QVERIFY(!QFileInfo::exists(settingsDir.filePath("false.srt")));
    }
    void service_shutdown() {
        serviceSettings(); SubtitleService service; auto tap = service.beginRecording(pathOf(settingsDir.filePath("shutdown.mp4"))); QVERIFY(tap);
        QTest::qWait(100); QElapsedTimer timer; timer.start(); service.shutdown(20); QVERIFY(timer.elapsed() < 50);
        QTRY_VERIFY(service.lastError().contains(QStringLiteral("未完成")));
    }
    void service_health_l3() {
        serviceSettings();
        // init() already scales the real 10 s health window to 200 ms. CPU
        // attribution is independent of frame drops and must also exceed 0.2.
        ScopedEnvironment cpu("SUBREC_TEST_ASR_HOST_CPU_CORES", "0.5");
        QList<int> levels;
        RecorderHealth health;
        int samples = 0;
        bool unhealthy = false;
        SubtitleService service;
        connect(&service, &SubtitleService::changed, &service, [&] { levels << service.degradeLevel(); });
        auto tap = service.beginRecording(pathOf(settingsDir.filePath("health.mp4"))); QVERIFY(tap);
        service.onRecorderHealth(health);
        QTimer sampler(&service);
        sampler.setInterval(20);
        connect(&sampler, &QTimer::timeout, &service, [&] {
            health.videoFrames += 100;
            if (unhealthy) ++health.videoTickDrops; // 1%, above the unchanged 0.2% criterion.
            service.onRecorderHealth(health);
            ++samples;
        });
        sampler.start();
        // Observe healthy frames for several full windows, not just one tick.
        QTRY_VERIFY_WITH_TIMEOUT(samples >= 30, 5000);
        QCOMPARE(service.degradeLevel(), 0);
        for (int level : levels) QCOMPARE(level, 0);
        unhealthy = true;
        QTRY_COMPARE_WITH_TIMEOUT(service.degradeLevel(), 3, 5000);
        QCOMPARE(service.degradeReason(), QStringLiteral("优先保证录制流畅"));
        QCOMPARE(service.lagSeconds(), qreal(0)); // No audio backlog can trigger this transition.
        for (int level : levels) QVERIFY(level == 0 || level == 3);
        unhealthy = false;
        const int recoveredAt = samples;
        QTRY_VERIFY_WITH_TIMEOUT(samples >= recoveredAt + 30, 5000);
        QCOMPARE(service.degradeLevel(), 3); // L3 requires explicit restoration.
        sampler.stop(); service.endRecording(false);
        QTRY_COMPARE_WITH_TIMEOUT(service.state(), QString("idle"), 5000);
        service.shutdown(100);
    }
    void rec_startup_baseline() {
        // O2 (o5 on 02207d8): one capture-start stale stamp plus model-load CPU sent the job
        // to L3 "rec" on the first full window. 3 frames per 20 ms sample keep that single
        // drop above the unchanged 0.2 % criterion (1 of ~30 frames per scaled 200 ms window),
        // and the injected 1-core host CPU spans the model load as well.
        ScopedEnvironment cpu("SUBREC_TEST_ASR_HOST_CPU_CORES", "1");
        for (const bool slowLoad : {true, false}) {
            Fixture f;
            // Slow: load is held for 400 ms (two windows), as in o5. Fast: the fake engine
            // opens at once, so only the two-snapshot rule keeps the first drop out.
            if (slowLoad) f.factory.script = replay("expect hello\nreply-hello\nexpect load\nsleep 400\nsend {\"type\":\"loaded\",\"backend\":\"cpu\",\"loadMs\":400}\nexpect open\nsleep 4000\n");
            RecorderHealth health; f.runner.onHealthSample(health);
            int samples = 0; bool unhealthy = false;
            QTimer sampler; sampler.setInterval(20);
            connect(&sampler, &QTimer::timeout, &f.runner, [&] {
                health.videoFrames += 3;
                // Second snapshot carries the startup artifact (o5: frame 2's stale stamp), so
                // the controller's first window normally starts drop-free and would count it.
                if (samples == 1 || unhealthy) ++health.videoTickDrops;
                f.runner.onHealthSample(health); ++samples;
            });
            f.submit(); sampler.start();
            // (1) Neither the startup drop nor load CPU may count: the first level emission is
            // the host's loaded/open (or an early L3); then observe three full windows.
            QTRY_VERIFY_WITH_TIMEOUT(!f.levels.isEmpty(), 3000);
            const int openedAt = samples;
            QTRY_VERIFY_WITH_TIMEOUT(samples >= openedAt + 30, 3000);
            QVERIFY2(!f.hasLevel(3), slowLoad ? "slow load" : "fast load");
            // (2) Sustained drops while the open host uses CPU still go to L3 "rec" at once.
            unhealthy = true;
            QTRY_VERIFY_WITH_TIMEOUT(f.hasLevel(3), 3000);
            bool rec = false;
            for (auto &args : f.levels) if (args[1].toInt() == 3) rec = args[2].toString() == "rec";
            QVERIFY(rec);
            sampler.stop();
        }
    }
    void rec_evidence() {
        serviceSettings();
        ScopedEnvironment cpu("SUBREC_TEST_ASR_HOST_CPU_CORES", "0.5");
        SubtitleService service;
        auto tap = service.beginRecording(pathOf(settingsDir.filePath("evidence.mp4"))); QVERIFY(tap);
        RecordingEvidenceCollector collector; collector.reset(1);
        RecorderHealth health;
        int samples = 0;
        int phase = 0;
        bool early = false, paired = false, burst = false;
        QTimer sampler; sampler.setInterval(20);
        connect(&sampler, &QTimer::timeout, &service, [&] {
            const auto now = SteadyClock{}.nowMs();
            health.videoFrames += 100;
            if (phase == 1 && !early) {
                collector.observe(now, now * 1000, RecordingSlot::Early, health.videoFrames);
                ++health.videoTickDrops; early = true;
            } else if (phase == 1 && !paired) {
                collector.observe(now, now * 1000, RecordingSlot::Lagged, health.videoFrames, 1);
                ++health.videoTickDrops; paired = true;
            } else if (phase == 2 && !burst) {
                collector.observe(now, now * 1000, RecordingSlot::Lagged, health.videoFrames, 4);
                health.videoTickDrops += 4; burst = true;
            }
            collector.advance(now, health.videoFrames, health.videoTickDrops, true);
            service.onRecorderHealth(health, collector.snapshot());
            ++samples;
        });
        sampler.start();
        QTRY_VERIFY_WITH_TIMEOUT(samples >= 40, 5000);
        QCOMPARE(service.degradeLevel(), 0);
        phase = 1;
        QTRY_VERIFY_WITH_TIMEOUT(paired, 1000);
        const int pairAt = samples;
        QTRY_VERIFY_WITH_TIMEOUT(samples >= pairAt + 30, 3000);
        QCOMPARE(service.degradeLevel(), 0);
        phase = 2;
        QTRY_COMPARE_WITH_TIMEOUT(service.degradeLevel(), 3, 3000);
        QCOMPARE(service.degradeReason(), QStringLiteral("优先保证录制流畅"));
        const int burstAt = samples;
        QTRY_VERIFY_WITH_TIMEOUT(samples >= burstAt + 30, 3000);
        QCOMPARE(service.degradeLevel(), 3);
        sampler.stop(); service.endRecording(false); service.shutdown(100);
    }
    void rec_probe_clear_data() {
        QTest::addColumn<bool>("pairRate");
        QTest::newRow("lagged_only") << false;
        QTest::newRow("pair_rate") << true;
    }
    void rec_probe_clear() {
        QFETCH(bool, pairRate);
        serviceSettings();
        RecProbeFixture probe; probe.pairRate = pairRate;
        probe.start(settingsDir.filePath("clear.mp4"));
        QTRY_COMPARE_WITH_TIMEOUT(probe.service.degradeLevel(), 2, 5000);
        QVERIFY(probe.elapsed.elapsed() >= probe.probeMs - 250);
        QCOMPARE(probe.service.degradeReason(), QStringLiteral("字幕正在追赶"));
        QCOMPARE(probe.log.count("from= 3 to= 2 reason= \"recClear\""), 1);
        QTRY_COMPARE_WITH_TIMEOUT(probe.log.count("[SubDiag:rec] probe result=clear"), 1, 1000);
        probe.cpu.set(0.5);
        QTest::qWait(probe.windowMs + 250);
        QCOMPARE(probe.service.degradeLevel(), 2);
        probe.sample(4);
        QTRY_COMPARE_WITH_TIMEOUT(probe.service.degradeLevel(), 3, 1000);
        QVERIFY(probe.log.count("qualification= burst") > 0);
        QCOMPARE(probe.log.count("[SubDiag:rec] probe start"), 1);
    }
    void rec_probe_confirmed() {
        serviceSettings();
        RecProbeFixture probe; probe.start(settingsDir.filePath("confirmed.mp4"));
        probe.lossy = false;
        QTRY_COMPARE_WITH_TIMEOUT(probe.log.count("[SubDiag:rec] probe result=confirmed"), 1, 5000);
        QVERIFY(probe.elapsed.elapsed() >= probe.probeMs - 250);
        QCOMPARE(probe.service.degradeLevel(), 3);
        QCOMPARE(probe.log.count("recClear"), 0);
    }
    void rec_probe_capture_paused() {
        serviceSettings();
        RecProbeFixture probe; probe.start(settingsDir.filePath("paused.mp4"));
        QTest::qWait(probe.windowMs / 2);
        probe.running = false;
        QTest::qWait(probe.windowMs);
        probe.running = true;
        QTest::qWait(probe.windowMs);
        QCOMPARE(probe.service.degradeLevel(), 3);
        QCOMPARE(probe.log.count("[SubDiag:rec] probe result="), 0);
        QTRY_COMPARE_WITH_TIMEOUT(probe.service.degradeLevel(), 2, 2500);
        QVERIFY(probe.elapsed.elapsed() >= probe.probeMs + probe.windowMs - 375);
        QTRY_COMPARE_WITH_TIMEOUT(probe.log.count("[SubDiag:rec] probe result=clear"), 1, 1000);
    }
    void rec_probe_finishing() {
        serviceSettings();
        const auto script = replay("expect hello\nreply-hello\nhb 50\nexpect load\nsend {\"type\":\"loaded\",\"backend\":\"cpu\",\"loadMs\":0}\nexpect open\n"
            "send {\"type\":\"final\",\"jobId\":1,\"id\":0,\"b16k\":0,\"e16k\":16000,\"text\":\"first\",\"decodeMs\":10}\n"
            "expect pause\nexpect resume\nexpect setLevel\nexpect finish\nsleep 2800\n"
            "send {\"type\":\"final\",\"jobId\":1,\"id\":1,\"b16k\":48000,\"e16k\":64000,\"text\":\"last\",\"decodeMs\":10}\n"
            "send {\"type\":\"done\",\"jobId\":1}\n");
        ScopedEnvironment executable("SUBREC_TEST_ASR_EXE", QCoreApplication::applicationFilePath().toUtf8());
        ScopedEnvironment replayScript("SUBREC_D_REPLAY_SCRIPT", script.toUtf8());
        RecProbeFixture probe; probe.start(settingsDir.filePath("finishing.mp4"));
        const auto srt = settingsDir.filePath("finishing.srt");
        QTest::qWait(probe.windowMs / 2);
        QVERIFY(read(srt + ".part").contains("first"));
        probe.service.endRecording(true);
        QTRY_COMPARE_WITH_TIMEOUT(probe.service.state(), QString("done"), 6000);
        QCOMPARE(probe.log.count("[SubDiag:rec] probe result="), 0);
        QCOMPARE(probe.log.count("recClear"), 0);
        std::vector<Cue> cues; QVERIFY(parseSrt(read(srt).toStdString(), cues));
        QCOMPARE(cues.size(), size_t(2));
        QCOMPARE(cues.front().text, std::string("first"));
        QCOMPARE(cues.back().text, std::string("last"));
        QVERIFY(!QFileInfo::exists(srt + ".part"));
    }
    void rec_probe_restore_live() {
        serviceSettings();
        RecProbeFixture probe; probe.start(settingsDir.filePath("manual.mp4"));
        probe.lossy = false;
        QTest::qWait(probe.windowMs);
        probe.service.restoreLive();
        QTRY_COMPARE_WITH_TIMEOUT(probe.service.degradeLevel(), 2, 1000);
        QCOMPARE(probe.log.count("from= 3 to= 2 reason= \"manual\""), 1);
        probe.cpu.set(0.5);
        QTest::qWait(probe.windowMs);
        probe.sample(4);
        QTRY_COMPARE_WITH_TIMEOUT(probe.service.degradeLevel(), 3, 1000);
        probe.service.restoreLive();
        QTest::qWait(probe.probeMs + 250);
        QCOMPARE(probe.service.degradeLevel(), 3);
        QCOMPARE(probe.log.count("from= 3 to= 2 reason= \"manual\""), 1);
        QCOMPARE(probe.log.count("[SubDiag:rec] probe start"), 1);
        QCOMPARE(probe.log.count("[SubDiag:rec] probe result="), 0);
    }
    void service_engine_request_provider() {
        // Exercise both the live resource limits and the unmodified after-mode
        // request, for provider success, no provider, and provider nullopt.
        for (const QString mode : {QString("live"), QString("after")}) {
            for (int variant = 0; variant < 3; ++variant) {
                serviceSettings();
                const auto stem = QString("provider-%1-%2").arg(mode).arg(variant);
                const auto capturePath = settingsDir.filePath(stem + ".load.json");
                const auto fallbackDir = settingsDir.filePath("settings-model");
                const auto providedDir = settingsDir.filePath("provider-model");
                {
                    QSettings cfg(settingsPath, QSettings::IniFormat);
                    cfg.setValue("asr/mode", mode);
                    cfg.setValue("asr/engineId", "sherpa-onnx");
                    cfg.setValue("asr/modelId", "settings-id");
                    cfg.setValue("asr/modelDir", fallbackDir);
                    cfg.setValue("asr/language", "en");
                    cfg.setValue("asr/threads", 3);
                    cfg.setValue("asr/speechPadMs", 321);
                    cfg.sync();
                }
                ScopedEnvironment capture("SUBREC_D_CAPTURE_REQUEST", capturePath.toUtf8());
                ScopedEnvironment executable("SUBREC_TEST_ASR_EXE", QCoreApplication::applicationFilePath().toUtf8());
                int calls = 0; QString requestedId;
                EngineRequest provided;
                provided.engineId = "fake"; provided.modelId = "provider-id"; provided.modelDir = pathOf(providedDir);
                provided.language = "ja"; provided.threads = 4; provided.backend = Backend::Vulkan;
                provided.vad.threshold = 0.75f; provided.vad.speechPadMs = 17; provided.initialPrompt = "provider prompt";
                SubtitleService service;
                if (variant != 1) service.setEngineRequestProvider([&](const QString &id) -> std::optional<EngineRequest> {
                    ++calls; requestedId = id;
                    if (variant == 2) return std::nullopt;
                    return provided;
                });
                auto tap = service.beginRecording(pathOf(settingsDir.filePath(stem + ".mp4"))); QVERIFY(tap);
                if (mode == "after") service.endRecording(true);
                QTRY_VERIFY_WITH_TIMEOUT(!read(capturePath).isEmpty(), 10000);
                const auto request = QJsonDocument::fromJson(read(capturePath)).object()["request"].toObject();
                QVERIFY(!request.isEmpty());
                QCOMPARE(calls, variant == 1 ? 0 : 1);
                if (variant != 1) QCOMPARE(requestedId, QString("settings-id"));
                QCOMPARE(request["engineId"].toString(), variant == 0 ? QString("fake") : QString("sherpa-onnx"));
                QCOMPARE(request["modelId"].toString(), variant == 0 ? QString("provider-id") : QString("settings-id"));
                QCOMPARE(pathOf(request["modelDir"].toString()), pathOf(variant == 0 ? providedDir : fallbackDir));
                QCOMPARE(request["language"].toString(), QString("en"));
                QCOMPARE(request["threads"].toInt(), mode == "live" ? (QThread::idealThreadCount() > 4 ? 2 : 1) : 3);
                QCOMPARE(request["backend"].toString(), mode == "live" ? QString("cpu") : variant == 0 ? QString("vulkan") : QString("auto"));
                QCOMPARE(request["vad"].toObject()["speechPadMs"].toInt(), 321);
                QCOMPARE(request["vad"].toObject()["threshold"].toDouble(), variant == 0 ? 0.75 : 0.5);
                QCOMPARE(request["initialPrompt"].toString(), variant == 0 ? QString("provider prompt") : QString{});
                if (mode == "live") service.endRecording(false);
                QTRY_COMPARE_WITH_TIMEOUT(service.state(), mode == "live" ? QString("idle") : QString("done"), 10000);
                service.shutdown(100);
            }
        }
    }
    void service_throttle() {
        // Drive the actual queued Service mirror with 50 Hz scripted partials.
        serviceSettings(); QElapsedTimer elapsed;
        auto script = replay("expect hello\nreply-hello\nexpect load\nsend {\"type\":\"loaded\",\"backend\":\"cpu\",\"loadMs\":0}\nexpect open\n" + partialBurst());
        // A test-only relay supplies the script to C's unchanged fakehost.
        qputenv("SUBREC_TEST_ASR_EXE", QCoreApplication::applicationFilePath().toUtf8()); qputenv("SUBREC_D_REPLAY_SCRIPT", script.toUtf8());
        SubtitleService replayService; auto replayTap = replayService.beginRecording(pathOf(settingsDir.filePath("throttle2.mp4"))); QVERIFY(replayTap);
        QList<qint64> updates; elapsed.restart();
        connect(&replayService, &SubtitleService::currentLineChanged, &replayService, [&] { updates << elapsed.elapsed(); QCOMPARE(replayService.currentLine(), replayService.currentConfirmed() + replayService.currentTentative()); });
        // LocalAgreement freezes "word 1", so "word 59" displays as "word 19"
        // with tentative "9". Earlier partials can match too: require the display
        // to stay unchanged for more than one refresh tick before settling.
        QTRY_VERIFY_WITH_TIMEOUT(replayService.currentLine() == QStringLiteral("word 19")
                                 && replayService.currentTentative() == QStringLiteral("9")
                                 && !updates.isEmpty() && elapsed.elapsed() - updates.last() >= 300, 5000);
        QTest::qWait(250);
        QStringList timestamps;
        for (const auto update : updates) timestamps << QString::number(update);
        const auto diagnostics = QString("currentLine update timestamps (ms): [%1]").arg(timestamps.join(", ")).toUtf8();
        QVERIFY2(updates.size() >= 3, diagnostics.constData());
        const qint64 window = updates.last() - updates.first();
        // 4 Hz means 250 ms between updates; allow 20 ms scheduling jitter per gap.
        // N updates span N - 1 gaps, starting at the first observed update.
        QVERIFY2(updates.size() <= window / 230 + 1, diagnostics.constData());
        for (int n = 1; n < updates.size(); ++n)
            QVERIFY2(updates[n] - updates[n-1] >= 230, diagnostics.constData());
        replayService.endRecording(false); replayService.shutdown(100);
    }
    QByteArray partialBurst() {
        QByteArray body;
        for (int n = 0; n < 60; ++n) {
            QJsonObject p{{"type", "partial"}, {"jobId", 1}, {"id", 0}, {"b16k", 0}, {"upto16k", 16000}, {"text", QString("word %1").arg(n)}, {"seq", n}};
            body += "send " + QJsonDocument(p).toJson(QJsonDocument::Compact) + "\nsleep 20\n";
        }
        return body;
    }
#if SUBREC_TAP_HAS_FFMPEG
    void tap_realtime() { tapScenario("rtf=0.1", 0); }
    void tap_rtf_l1() { tapScenario("rtf=0.8", 1); }
    void tap_rtf_l2() { tapScenario("rtf=1.5", 2); }
    void tap_crash() { tapScenario("crashAtSeg=3", 0); }
    void tap_hang() { tapScenario("hangAtSeg=3", 0); }
    void tap_poison() { tapScenario("crashAtSeg=3", 0, true); }
    void tap_oom() { tapScenario("oomAtSeg=3", 3); }
    void tap_illegal() {
        serviceSettings("illegalInstr"); SubtitleService service; auto tap = service.beginRecording(pathOf(settingsDir.filePath("illegal.mp4"))); QVERIFY(tap);
        QTRY_COMPARE(service.state(), QString("unavailable")); QVERIFY(!service.available()); service.endRecording(false); service.shutdown(100);
    }
    void tapScenario(QString options, int expectedLevel, bool poison = false) {
        serviceSettings(options);
        if (poison) {
            QSettings cfg(settingsPath, QSettings::IniFormat); cfg.setValue("asr/speechPadMs", 0); cfg.sync();
            qputenv("SUBREC_TEST_ASR_EXE", QCoreApplication::applicationFilePath().toUtf8());
            qputenv("SUBREC_D_FAULT_ATTEMPTS", settingsDir.filePath("attempts").toUtf8());
        }
        SubtitleService service;
        auto video = settingsDir.filePath("tap.mp4"); auto tap = service.beginRecording(pathOf(video)); QVERIFY(tap);
        int maxLevel = 0; connect(&service, &SubtitleService::changed, &service, [&] { maxLevel = std::max(maxLevel, service.degradeLevel()); });
        // 8 segments: 320 ms speech, 640 ms silence. Default VAD endpoint is 500 ms.
        // The 30 s tap ring holds the entire synthetic recording.
        const int segments = 8;
        std::vector<float> pcm(480);
        AVFrame frame{}; frame.sample_rate = 48000; frame.nb_samples = 480; frame.ch_layout.nb_channels = 1; frame.format = AV_SAMPLE_FMT_FLT;
        frame.data[0] = reinterpret_cast<uint8_t *>(pcm.data()); frame.extended_data = frame.data;
        for (int block = 0; block < segments * 96; ++block) {
            for (int n = 0; n < 480; ++n) pcm[n] = block % 96 < 32 ? float(0.8 * std::sin(6.283185307 * 440 * (block * 480 + n) / 48000)) : 0.f;
            frame.pts = block * 480; tap->push(frame);
        }
        QCOMPARE(tap->stats().droppedBlocks, uint64_t(0));
        if (expectedLevel) QTRY_VERIFY_WITH_TIMEOUT(maxLevel >= expectedLevel, 10000);
        else if (!poison) QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(settingsDir.filePath("tap.srt.part")), 5000);
        service.endRecording(true); QTRY_COMPARE_WITH_TIMEOUT(service.state(), QString("done"), 15000);
        auto document = QJsonDocument::fromJson(read(settingsDir.filePath("tap.subrec.json"))).object(); QVERIFY(!document["incomplete"].toBool());
        std::vector<Cue> cues; QVERIFY(parseSrt(read(settingsDir.filePath("tap.srt")).toStdString(), cues));
        if (!poison) QCOMPARE(int(cues.size()), segments);
        else {
            QCOMPARE(int(cues.size()), segments - 1);
            for (int n = 0; n < int(cues.size()); ++n) {
                const int original = n >= 3 ? n + 1 : n;
                QVERIFY(std::abs(cues[n].beginMs - original * 960) < 40);
                QVERIFY(std::abs(cues[n].endMs - (original * 960 + 320)) < 40);
            }
            QVERIFY(service.lastError().contains(QStringLiteral("跳过")));
        }
        service.shutdown(100);
    }
#endif
};
int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    if (app.arguments().filter("--role=").size()) {
        QString replayScript, recordLoad;
        for (const auto &arg : app.arguments()) {
            if (arg.startsWith("--replay-script=")) replayScript = arg.mid(16);
            else if (arg.startsWith("--record-load=")) recordLoad = arg.mid(14);
        }
        if (!replayScript.isEmpty()) return replayWithCapture(replayScript, recordLoad);
        const auto capturePath = QString::fromUtf8(qgetenv("SUBREC_D_CAPTURE_REQUEST"));
        if (!capturePath.isEmpty()) return captureRequests(capturePath);
        // Test-only relay: forwards stdin/stdout to C's unchanged scripted host.
        QProcess child;
        child.setProcessChannelMode(QProcess::ForwardedChannels);
        child.setInputChannelMode(QProcess::ForwardedInputChannel);
        const auto attemptsPath = QString::fromUtf8(qgetenv("SUBREC_D_FAULT_ATTEMPTS"));
        if (!attemptsPath.isEmpty()) {
            int attempt = read(attemptsPath).toInt();
            QFile file(attemptsPath); if (!file.open(QIODevice::WriteOnly)) return 3;
            file.write(QByteArray::number(attempt + 1)); file.close();
            // C1 restarts IDs at zero: inject the SAME absolute interval twice.
            const QString options = attempt == 0 ? "crashAtSeg=3" : attempt == 1 ? "crashAtSeg=0" : "rtf=0";
            child.start(ASR_EXE, {"--engine=fake", "--fake=" + options, "--parent-pid=" + QString::number(app.applicationPid())});
        } else child.start(FAKEHOST_EXE, {"--script=" + QString::fromUtf8(qgetenv("SUBREC_D_REPLAY_SCRIPT"))});
        if (!child.waitForStarted()) return 2;
        QObject::connect(&child, &QProcess::finished, &app, [&](int code) { app.exit(code); });
        return app.exec();
    }
    ServiceTests test; return QTest::qExec(&test, argc, argv);
}
#include "service_tests.moc"
