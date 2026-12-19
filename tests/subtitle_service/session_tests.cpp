#include "subtitle/core/subtitle_writers.h"
#include "subtitle/live/subtitle_merger.h"
#include "subtitle/service/subtitle_service.h"
#include "subtitle/service/subtitle_session.h"
#include "subtitle/tap/audio_tap.h"
#include "tests/subtitle_runtime/fake_asr_backend.h"
#include "tests/subtitle_tap/test_support.h"

#include <QFile>
#include <QSettings>
#include <QTemporaryDir>
#include <QThread>
#include <QtTest>

using namespace subtitle;

namespace {
void feed(AudioTap &tap, int firstMs, int durationMs = 500)
{
    Frame frame(durationMs * 48);
    frame.av.pts = firstMs * 48;
    std::fill(frame.first.begin(), frame.first.end(), 0.5f);
    tap.push(frame.av);
}

QByteArray read(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
}

std::vector<Cue> cues(const QString &path)
{
    std::vector<Cue> result;
    if (!parseSrt(read(path).toStdString(), result)) result.clear();
    return result;
}

struct TestClock final : IClock {
    std::atomic<int64_t> now{0};
    int64_t nowMs() const override { return now.load(); }
};

struct Fixture : QObject {
    QTemporaryDir dir;
    QString video = dir.filePath("record.mp4"), srt = dir.filePath("record.srt"), part = srt + ".part";
    std::shared_ptr<AudioTap> tap = std::make_shared<AudioTap>();
    TestClock clock;
    QThread thread;
    SubtitleSession *session = nullptr;
    QString finished;
    QStringList states, lines;
    std::atomic<uint64_t> splices{0};
    int failure = 0;

    void start(SubtitleSessionDeps deps = {}, EngineRequest request = {})
    {
        deps.clock = &clock;
        deps.backend = std::make_unique<FakeAsrBackend>();
        session = new SubtitleSession(1, std::move(deps));
        thread.setObjectName("subtitle");
        session->moveToThread(&thread);
        connect(&thread, &QThread::finished, session, &QObject::deleteLater);
        connect(session, &SubtitleSession::finished, this, [this](JobId, QString path) { finished = path; });
        connect(session, &SubtitleSession::failed, this, [this](JobId, int code, QString) { failure = code; });
        connect(session, &SubtitleSession::stateChanged, this, [this](JobId, QString state, double) { states << state; });
        connect(session, &SubtitleSession::stateChanged, session, [this] { splices = session->diagnostics().splices; });
        connect(session, &SubtitleSession::currentSplitChanged, this, [this](JobId, QString solid, QString draft) {
            lines << solid + "|" + draft;
        });
        thread.start();
        QMetaObject::invokeMethod(session, [this, request] {
            LiveConfig live;
            live.partFlushIntervalMs = 500;
            session->start(video, tap, request, {}, live);
        }, Qt::QueuedConnection);
    }

    void end(bool success = true)
    {
        QMetaObject::invokeMethod(session, [this, success] { session->endRecording(success); }, Qt::QueuedConnection);
    }

    ~Fixture() override
    {
        thread.quit();
        thread.wait();
    }
};

struct Factory final : AsrBackendFactory {
    std::unique_ptr<FakeAsrBackend> next = std::make_unique<FakeAsrBackend>();
    std::atomic<int> creates{0};
    std::unique_ptr<IAsrBackend> create(AsrExecutor executor, Status *status) override
    {
        ++creates;
        if (executor != AsrExecutor::InProcess) {
            *status = Status::error(ErrorCode::NotSupported);
            return {};
        }
        return next ? std::move(next) : std::make_unique<FakeAsrBackend>();
    }
};

struct Finalizer final : IOfflineSubtitleFinalizer {
    bool accepts(const FinalizeContext &context) const override
    {
        return QThread::currentThread()->objectName() == "subtitle" && context.mp4Finalized &&
            context.total16k == 8000 && !cues(QString::fromStdString(context.srt.u8string())).empty();
    }
    Status run(const FinalizeContext &, SubtitleDocument &doc, const std::atomic<bool> &cancel) override
    {
        if (cancel || QThread::currentThread() == QCoreApplication::instance()->thread())
            return Status::error(ErrorCode::Cancelled);
        const auto tail = doc.revisableTail(1);
        if (tail.empty()) return Status::error(ErrorCode::NotReady);
        tail.front()->text = "refined";
        return {};
    }
};
}

class SessionTests : public QObject {
    Q_OBJECT
    QTemporaryDir dir;
    QSettings settings{dir.filePath("asr.ini"), QSettings::IniFormat};
private slots:
    void init()
    {
        QVERIFY(dir.isValid());
        qputenv("SUBREC_AUTOTEST_SCENARIO", "subtitle-session");
        qputenv("SUBREC_TEST_ASR_SETTINGS", settings.fileName().toUtf8());
        qunsetenv("SUBREC_TEST_ASR_EXE");
        qunsetenv("SUBREC_TEST_ASR_FAKE");
        settings.clear();
        settings.setValue("asr/mode", "live");
        settings.sync();
    }

    void session_final_to_srt_part_throttled()
    {
        Fixture fixture;
        EngineRequest request;
        request.stream.emplace();
        fixture.start({}, request);
        feed(*fixture.tap, 0);
        QTRY_VERIFY(fixture.lines.contains("fina|l"));
        QVERIFY(!QFileInfo::exists(fixture.part));
        fixture.tap->markSplice();
        QTRY_COMPARE(cues(fixture.part).size(), size_t(1));
        feed(*fixture.tap, 500);
        fixture.tap->markSplice();
        QTRY_COMPARE(fixture.splices.load(), uint64_t(2));
        QTRY_COMPARE(fixture.lines.last(), "|");
        QCOMPARE(cues(fixture.part).size(), size_t(1));
        fixture.clock.now = 500;
        QTRY_COMPARE(cues(fixture.part).size(), size_t(2));
        fixture.end(false);
        QTRY_COMPARE(fixture.failure, int(ErrorCode::JobCancelled));
        QVERIFY(!QFileInfo::exists(fixture.srt));
        QCOMPARE(cues(fixture.part).size(), size_t(2));
    }

    void session_finalize_writes_srt_atomically()
    {
        for (bool blockRename : {false, true}) {
            Fixture fixture;
            QFile original(fixture.srt);
            QVERIFY(original.open(QIODevice::WriteOnly));
            original.write("previous");
            original.close();
            if (blockRename) QVERIFY(QDir().mkdir(fixture.srt + ".tmp"));
            SubtitleSessionDeps deps;
            deps.finalizer = std::make_unique<Finalizer>();
            fixture.start(std::move(deps));
            feed(*fixture.tap, 0);
            fixture.tap->finish();
            QTRY_COMPARE(cues(fixture.part).size(), size_t(1));
            QCOMPARE(read(fixture.srt), "previous");
            fixture.end();
            if (blockRename) {
                QTRY_COMPARE(fixture.failure, int(ErrorCode::SrtTargetNotWritable));
                QCOMPARE(read(fixture.srt), "previous");
                QVERIFY(fixture.finished.isEmpty());
                continue;
            }
            QTRY_COMPARE(fixture.finished, fixture.srt);
            QCOMPARE(fixture.failure, 0);
            QVERIFY(fixture.states.contains("finishing"));
            QCOMPARE(fixture.states.last(), "done");
            const auto live = cues(fixture.dir.filePath("record.live.srt"));
            QCOMPARE(live.size(), size_t(1));
            QCOMPARE(live.front().text, std::string("final"));
            QCOMPARE(cues(fixture.srt).size(), size_t(1));
            QCOMPARE(cues(fixture.srt).front().text, std::string("refined"));
            QVERIFY(!QFileInfo::exists(fixture.part));
            QVERIFY(fixture.dir.isValid() && QDir(fixture.dir.path()).entryList({"*.tmp"}).isEmpty());
        }
    }

    void session_boundary_blocks_cue_crossing()
    {
        Fixture fixture;
        feed(*fixture.tap, 0);
        fixture.tap->markSplice();
        feed(*fixture.tap, 500);
        fixture.start();
        fixture.end();
        QTRY_COMPARE(fixture.finished, fixture.srt);
        const auto result = cues(fixture.srt);
        QCOMPARE(result.size(), size_t(2));
        QCOMPARE(result[0].beginMs, 0);
        QCOMPARE(result[0].endMs, 500);
        QCOMPARE(result[1].beginMs, 500);
        QCOMPARE(result[1].endMs, 1000);
    }

    void session_backend_open_failure_sets_unavailable()
    {
        Factory factory;
        factory.next->openStatus = Status::error(ErrorCode::EngineSymbolMissing, "missing symbol");
        SubtitleService service;
        service.setBackendFactory(&factory);
        QVERIFY(service.available());
        auto tap = service.beginRecording(dir.filePath("failure.mp4").toStdString());
        QVERIFY(tap);
        QTRY_COMPARE(service.state(), "unavailable");
        QVERIFY(!service.available());
        QCOMPARE(service.degradeLevel(), 4);
        QVERIFY(service.lastError().contains("302"));
        feed(*tap, 0);
        QTRY_COMPARE(tap->backlogSamples(), 0);
        service.endRecording(true);
        QCOMPARE(service.state(), "unavailable");
        QVERIFY(!QFileInfo::exists(dir.filePath("failure.srt")));
        QVERIFY(!service.beginRecording(dir.filePath("retry.mp4").toStdString()));
    }

    void session_dropped_ranges_logged()
    {
        settings.setValue("asr/maxLagMs", 100);
        settings.setValue("asr/keepMs", 50);
        settings.sync();
        Factory factory;
        auto *backend = factory.next.get();
        backend->hold = true;
        SubtitleService service;
        service.setBackendFactory(&factory);
        auto tap = service.beginRecording(dir.filePath("lag.mp4").toStdString());
        QVERIFY(tap);
        QTest::ignoreMessage(QtInfoMsg, "[SubDiag:obs] job=1 dropped begin16k=0 end16k=14400 archived=1");
        feed(*tap, 1000);
        QTRY_COMPARE(service.state(), "lagging");
        QCOMPARE(service.degradeLevel(), 0);
        QCOMPARE(service.degradeReason(), QStringLiteral("识别跟不上，已跳过部分音频"));
        service.restoreLive();
        QTRY_VERIFY(serviceDiagnostics(&service).lagDropEvents >= 2);
        QCOMPARE(service.state(), "lagging");
        backend->hold = false;
        QTRY_COMPARE(service.state(), "live");
        QVERIFY(service.degradeReason().isEmpty());
        QVERIFY(service.refineState().isEmpty());
        service.endRecording(true);
        QTRY_COMPARE(service.state(), "done");
        const auto snapshot = serviceDiagnostics(&service);
        QCOMPARE(snapshot.received16k, 24000);
        QCOMPARE(snapshot.fed16k + int64_t(snapshot.lagDroppedSamples16k), snapshot.received16k);
        QCOMPARE(snapshot.splices, uint64_t(0));
        QCOMPARE(snapshot.tapEmergencyDrops, uint64_t(0));
        QCOMPARE(service.degradeLevel(), 0);
    }

    void service_pipeline_switch_obs_legacy()
    {
        qputenv("SUBREC_TEST_ASR_EXE", ASR_EXE);
        qputenv("SUBREC_TEST_ASR_FAKE", "rtf=0.01");
        settings.setValue("asr/engineId", "fake");
        settings.sync();
        Factory factory;
        SubtitleService service;
        service.setBackendFactory(&factory);
        auto tap = service.beginRecording(dir.filePath("default.mp4").toStdString());
        QVERIFY(tap);
        feed(*tap, 0);
        QTRY_VERIFY(serviceDiagnostics(&service).fed16k > 0);
        QCOMPARE(serviceDiagnostics(&service).streamN, uint64_t(0));
        settings.setValue("asr/pipeline", "legacy");
        settings.sync();
        service.reloadSettings();
        service.endRecording(true);
        QTRY_COMPARE(service.state(), "done");
        QCOMPARE(cues(service.lastSrtPath()).size(), size_t(1));
        QVERIFY(!QFileInfo::exists(dir.filePath("default.subtitle.wav")));
        tap = service.beginRecording(dir.filePath("legacy.mp4").toStdString());
        QVERIFY(tap);
        feed(*tap, 0);
        QTRY_VERIFY(QFileInfo::exists(dir.filePath("legacy.subtitle.wav")));
        service.endRecording(true);
        QTRY_COMPARE(service.state(), "done");
        QCOMPARE(factory.creates.load(), 1);
        settings.setValue("asr/pipeline", "obs");
        settings.setValue("asr/streamModelId", "draft");
        settings.sync();
        service.setEngineRequestProvider([](const QString &model) {
            EngineRequest request;
            request.engineId = "fake";
            if (model == "draft") request.stream.emplace().modelId = "draft";
            return request;
        });
        service.reloadSettings();
        tap = service.beginRecording(dir.filePath("stream.mp4").toStdString());
        QVERIFY(tap);
        feed(*tap, 0);
        QTRY_VERIFY(serviceDiagnostics(&service).streamN > 0);
        QTRY_VERIFY(!service.currentTentative().isEmpty());
        QCOMPARE(factory.creates.load(), 2);
        service.cancelCurrent();
        QTRY_COMPARE(service.state(), "idle");
        QVERIFY(!QFileInfo::exists(dir.filePath("stream.srt")));
    }
};

QTEST_GUILESS_MAIN(SessionTests)
#include "session_tests.moc"
