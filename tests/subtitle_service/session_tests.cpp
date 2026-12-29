#include "subtitle/core/subtitle_writers.h"
#include "subtitle/core/diagnostic_log.h"
#include "subtitle/live/subtitle_merger.h"
#include "subtitle/service/subtitle_service.h"
#include "subtitle/service/subtitle_session.h"
#include "subtitle/service/word_packs.h"
#include "subtitle/tap/audio_tap.h"
#include "tests/subtitle_runtime/fake_asr_backend.h"
#include "tests/subtitle_tap/test_support.h"

#include <QFile>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSettings>
#include <QTemporaryDir>
#include <QThread>
#include <QtTest>
#include <future>
#include <mutex>

using namespace subtitle;
#ifndef ASR_EXE
#define ASR_EXE "no-such-program" // built without the old pipeline
#endif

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

struct HostLaunchSpy {
    static inline std::atomic<int> starts{0};
    static inline QtMessageHandler previous = nullptr;

    HostLaunchSpy()
    {
        starts = 0;
        previous = qInstallMessageHandler([](QtMsgType type, const QMessageLogContext &context, const QString &message) {
            if (message.startsWith("[SubDiag:client] process started")) ++starts;
            if (previous) previous(type, context, message);
        });
    }
    ~HostLaunchSpy() { qInstallMessageHandler(previous); }
};

struct FailedArchive final : IAudioArchiveSink {
    bool enabled() const noexcept override { return true; }
    Status begin(const std::filesystem::path &) override { return Status::error(ErrorCode::SpoolOpenFailed); }
    Status append(const float *, size_t, int64_t) override { return Status::error(ErrorCode::NotReady); }
    void markBoundary(int64_t) noexcept override {}
    Status finish(bool) override { return Status::error(ErrorCode::NotReady); }
    std::filesystem::path path() const override { return {}; }
    Status lastError() const override { return Status::error(ErrorCode::SpoolOpenFailed); }
};

struct DiagnosticCapture final {
    static inline std::mutex mutex;
    static inline QStringList lines;
    static inline diagnostic::Sink previous = nullptr;

    static void capture(const char *line) noexcept
    {
        std::lock_guard<std::mutex> lock(mutex);
        lines << QString::fromUtf8(line);
    }

    DiagnosticCapture()
    {
        std::lock_guard<std::mutex> lock(mutex);
        lines.clear();
        previous = diagnostic::sink.exchange(&capture, std::memory_order_acq_rel);
    }

    ~DiagnosticCapture() { diagnostic::sink.store(previous, std::memory_order_release); }

    QStringList snapshot() const
    {
        std::lock_guard<std::mutex> lock(mutex);
        return lines;
    }
};

struct ObsTickCapture final {
    static inline std::mutex mutex;
    static inline QStringList lines;
    static inline QtMessageHandler previous = nullptr;

    ObsTickCapture()
    {
        std::lock_guard<std::mutex> lock(mutex);
        lines.clear();
        previous = qInstallMessageHandler([](QtMsgType type, const QMessageLogContext &context,
                                             const QString &message) {
            if (type == QtInfoMsg && message.startsWith("[SubDiag:obs] tick")) {
                std::lock_guard<std::mutex> lock(mutex);
                lines << message;
            }
            if (previous) previous(type, context, message);
        });
    }

    ~ObsTickCapture() { qInstallMessageHandler(previous); }

    QStringList snapshot() const
    {
        std::lock_guard<std::mutex> lock(mutex);
        return lines;
    }
};

struct ContextFinalizer final : IOfflineSubtitleFinalizer {
    mutable std::promise<FinalizeContext> observed;

    bool accepts(const FinalizeContext &context) const override
    {
        observed.set_value(context);
        return false;
    }

    Status run(const FinalizeContext &, SubtitleDocument &, const std::atomic<bool> &) override { return {}; }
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
    std::atomic<int64_t> fed{0};
    std::atomic<uint64_t> lagDropEvents{0};
    FakeAsrBackend *fake = nullptr;
    int failure = 0;

    void start(SubtitleSessionDeps deps = {}, EngineRequest request = {})
    {
        deps.clock = &clock;
        auto backend = std::make_unique<FakeAsrBackend>();
        fake = backend.get();
        deps.backend = std::move(backend);
        session = new SubtitleSession(1, std::move(deps));
        thread.setObjectName("subtitle");
        session->moveToThread(&thread);
        connect(&thread, &QThread::finished, session, &QObject::deleteLater);
        connect(session, &SubtitleSession::finished, this, [this](JobId, QString path) { finished = path; });
        connect(session, &SubtitleSession::failed, this, [this](JobId, int code, QString) { failure = code; });
        connect(session, &SubtitleSession::stateChanged, this, [this](JobId, QString state, double) { states << state; });
        connect(session, &SubtitleSession::stateChanged, session, [this] {
            const auto snapshot = session->diagnostics();
            splices = snapshot.splices;
            fed = snapshot.fed16k;
            lagDropEvents = snapshot.lagDropEvents;
        });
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
    mutable std::promise<FinalizeContext> observed;
    bool accepts(const FinalizeContext &context) const override
    {
        observed.set_value(context);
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

    enum class Exit { Timeout, Failure, Cancel };

    void checkRecovery(Exit exit)
    {
        QTemporaryDir output;
        Factory factory;
        auto *backend = factory.next.get();
        SubtitleService service;
        service.setBackendFactory(&factory);
        auto tap = service.beginRecording(output.filePath("recover.mp4").toStdString());
        QVERIFY(tap);
        const auto srt = output.filePath("recover.srt");
        const auto part = srt + ".part";
        for (int segment = 0; segment < 3; ++segment) {
            feed(*tap, segment * 500);
            tap->markSplice();
        }
        QTRY_COMPARE(serviceDiagnostics(&service).fed16k, 24000);
        QTRY_COMPARE(cues(part).size(), size_t(1));
        if (exit == Exit::Timeout) {
            backend->hold = true;
            const int before = backend->accepts;
            feed(*tap, 1500);
            QTRY_VERIFY(backend->accepts > before);
            service.endRecording(true);
            QCOMPARE(service.state(), "finishing");
            service.shutdown(50);
            QTRY_COMPARE(service.lastError(), QStringLiteral("字幕未完成，已保存恢复数据"));
            QCOMPARE(service.state(), "failed");
            QCOMPARE(service.degradeLevel(), 4);
            const auto sidecar = QJsonDocument::fromJson(read(output.filePath("recover.subrec.json"))).object();
            QVERIFY(sidecar["incomplete"].toBool());
            QCOMPARE(sidecar["segments"].toArray().size(), 3);
            QVERIFY(!QFileInfo::exists(part));
        } else if (exit == Exit::Failure) {
            backend->acceptStatus = Status::error(ErrorCode::EngineRecognizeFailed);
            feed(*tap, 1500);
            QTRY_COMPARE(service.state(), "failed");
            QVERIFY(service.lastError().contains("306"));
            service.endRecording(true);
        } else {
            service.cancelCurrent();
            QTRY_COMPARE(service.state(), "idle");
        }
        if (exit != Exit::Timeout) QVERIFY(!QFileInfo::exists(srt));
        const auto saved = cues(exit == Exit::Timeout ? srt : part);
        QCOMPARE(saved.size(), size_t(3));
        for (int segment = 0; segment < 3; ++segment) {
            QCOMPARE(saved[segment].beginMs, segment * 500);
            QCOMPARE(saved[segment].endMs, (segment + 1) * 500);
        }
    }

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
        settings.setValue("asr/draft", "off"); // finals only unless a test asks for drafts
        settings.sync();
    }

    void obs_drafts_come_from_the_final_model_by_default()
    {
        settings.setValue("asr/streamModelId", "streaming-paraformer-bilingual-zh-en-int8"); // no longer matters
        for (const bool rolling : {true, false}) {
            if (rolling) settings.remove("asr/draft");
            else settings.setValue("asr/draft", "off");
            settings.sync();
            Factory factory;
            auto *backend = factory.next.get();
            SubtitleService service;
            service.setBackendFactory(&factory);
            auto tap = service.beginRecording(dir.filePath("draft-source.mp4").toStdString());
            QVERIFY(tap);
            feed(*tap, 0);
            QTRY_VERIFY_WITH_TIMEOUT(backend->accepts.load() > 0, 5000);
            QCOMPARE(backend->request.stream.has_value(), rolling);
            if (rolling) {
                QCOMPARE(backend->request.stream->kind, std::string("rolling"));
                QVERIFY(backend->request.stream->modelDir.empty());
                QTRY_VERIFY_WITH_TIMEOUT(!service.currentLine().isEmpty(), 5000);
            }
            service.cancelCurrent();
            QTRY_COMPARE_WITH_TIMEOUT(service.state(), QStringLiteral("idle"), 5000);
        }
    }

    void session_glossary_corrects_drafts_and_finals()
    {
        Fixture fixture;
        SubtitleSessionDeps deps;
        deps.glossary = {{"传中", "", true, {"final"}}};
        EngineRequest request;
        request.stream.emplace();
        fixture.start(std::move(deps), request);
        feed(*fixture.tap, 0);
        QTRY_VERIFY(!fixture.lines.isEmpty());
        for (const auto &line : fixture.lines) QCOMPARE(QString(line).remove('|'), QStringLiteral("传中"));
        fixture.tap->markSplice();
        QTRY_COMPARE(cues(fixture.part).size(), size_t(1));
        QCOMPARE(cues(fixture.part)[0].text, std::string("传中"));
    }

    void word_packs_come_from_the_program_and_the_folder()
    {
        QTemporaryDir folder;
        const auto write = [&](const char *name, const QByteArray &bytes) {
            QFile file(folder.filePath(QString::fromUtf8(name)));
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write(bytes);
        };
        write("我的球员.txt", "赵松源\n匡兆镭\n");
        write("带名称.txt", "# 名称：测试词库\r\n# 说明：两个词\r\n传中\r\n优7=U17\r\n");
        write("空.txt", "# 只有注释\n");
        write("旧编码.txt", QByteArray::fromHex("b4abd6d0")); // 传中 in GBK
        write("太大.txt", QByteArray(int(WordPacks::maxFileBytes) + 1, 'a'));
        write("不是词库.md", "传中\n");
        WordPacks packs(folder.path());
        QHash<QString, QVariantMap> found;
        for (const auto &item : packs.list()) found.insert(item.toMap()["id"].toString(), item.toMap());
        QCOMPARE(found.size(), 6);
        const auto first = packs.list().front().toMap();
        QCOMPARE(first["id"].toString(), "football");
        QCOMPARE(first["name"].toString(), QStringLiteral("足球解说"));
        QVERIFY(first["builtIn"].toBool() && first["words"].toInt() > 30 && !first["enabled"].toBool());
        QCOMPARE(found[QStringLiteral("我的球员")]["words"].toInt(), 2);
        QCOMPARE(found[QStringLiteral("我的球员")]["name"].toString(), QStringLiteral("我的球员"));
        QCOMPARE(found[QStringLiteral("带名称")]["name"].toString(), QStringLiteral("测试词库"));
        QCOMPARE(found[QStringLiteral("带名称")]["note"].toString(), QStringLiteral("两个词"));
        QCOMPARE(found[QStringLiteral("带名称")]["words"].toInt(), 2);
        for (const auto &bad : {QStringLiteral("空"), QStringLiteral("旧编码"), QStringLiteral("太大")})
            QVERIFY2(!found[bad]["error"].toString().isEmpty() && !found[bad]["words"].toInt(), qPrintable(bad));

        QVERIFY(packs.entries().empty()); // nothing is on until the user says so
        packs.setEnabled({"football", QStringLiteral("我的球员"), QStringLiteral("已删除的")});
        std::string text = "赵颂员底线船中，对方在进区里包家，看一下第一个球，在城市的近郊";
        applyGlossary(text, packs.entries());
        QCOMPARE(QString::fromStdString(text), QStringLiteral("赵松源底线传中，对方在禁区里包夹，看一下第一个球，在城市的近郊"));

        // Two-character words can match across a word boundary; the built-in list must not.
        const QString right = QStringLiteral("员工们将在进攻时上场，这脚球在原地射门，身穿球衣的最近球队，这是球队附近区域，终场哨响，"
                                             "之后为球队到达门前，每条传球，全场传球，左腿射门，在面前封堵，只传球，一代球王，相反几次，"
                                             "球员们将听球迷的，洞穿对方大门，某些防守体系防不住，刘洋还是阿根廷球员");
        text = right.toStdString();
        packs.setEnabled({"football"});
        applyGlossary(text, packs.entries());
        QCOMPARE(QString::fromStdString(text), right);
        packs.setEnabled({"football", QStringLiteral("我的球员")});

        write("football.txt", "传中\n"); // the user's file replaces the one of the same name
        packs.reload();
        QCOMPARE(packs.entries().size(), size_t(3));
    }

    void word_packs_follow_the_files()
    {
        QTemporaryDir parent;
        const auto folder = parent.filePath(QStringLiteral("词库"));
        WordPacks packs(folder);
        QCOMPARE(packs.list().size(), 1); // only the built-in one, and no folder is made unasked
        QVERIFY(!QFileInfo::exists(folder));
        QVERIFY(packs.createFolder());
        packs.setEnabled({"mine"});
        QSignalSpy changed(&packs, &WordPacks::changed);
        const auto write = [&](const QByteArray &bytes) {
            QSaveFile file(folder + "/mine.txt"); // replaces the file, as editors do
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write(bytes);
            QVERIFY(file.commit());
        };
        write("传中\n");
        QTRY_COMPARE_WITH_TIMEOUT(packs.entries().size(), size_t(1), 5000);
        write("传中\n攻门\n");
        QTRY_COMPARE_WITH_TIMEOUT(packs.entries().size(), size_t(2), 5000);
        write("传中\n攻门\n下底\n");
        QTRY_COMPARE_WITH_TIMEOUT(packs.entries().size(), size_t(3), 5000);
        QVERIFY(QFile::remove(folder + "/mine.txt"));
        QTRY_COMPARE_WITH_TIMEOUT(packs.list().size(), 1, 5000);
        QVERIFY(changed.count() >= 4);
        const auto count = changed.count();
        packs.reload(); // nothing new
        QCOMPARE(changed.count(), count);
    }

    void word_packs_switch_while_recording()
    {
        const auto folder = dir.filePath(QStringLiteral("packs"));
        QVERIFY(QDir().mkpath(folder));
        {
            QFile file(folder + "/mine.txt");
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write("final=词库\n");
        }
        settings.setValue("asr/wordPackDir", folder);
        settings.remove("asr/wordPacks");
        settings.remove("asr/draft"); // live drafts
        settings.setValue("asr/glossary", QString());
        settings.sync();
        Factory factory;
        SubtitleService service;
        service.setBackendFactory(&factory);
        QCOMPARE(service.wordPacks().size(), 2);
        QSignalSpy listed(&service, &SubtitleService::wordPacksChanged);
        const auto video = dir.filePath("packs.mp4");
        auto tap = service.beginRecording(video.toStdString());
        QVERIFY(tap);
        int at = 0;
        const auto shows = [&](const QString &text) {
            QElapsedTimer wait;
            wait.start();
            while (service.currentLine() != text && wait.elapsed() < 5000) {
                feed(*tap, at, 200);
                at += 200;
                QTest::qWait(60);
            }
            return service.currentLine() == text;
        };
        QVERIFY(shows("final"));
        service.setWordPackEnabled("MINE", true);
        QVERIFY(shows(QStringLiteral("词库")));
        QCOMPARE(listed.count(), 1);
        QVERIFY(service.wordPacks().at(1).toMap()["enabled"].toBool());
        service.setWordPackEnabled("mine", false);
        QVERIFY(shows("final"));
        settings.sync();
        QVERIFY(settings.value("asr/wordPacks").toStringList().isEmpty());
        service.cancelCurrent();
        QTRY_COMPARE_WITH_TIMEOUT(service.state(), QStringLiteral("idle"), 5000);
        settings.remove("asr/wordPackDir");
    }

    void obs_threads_default_follows_the_cpu_and_the_setting_wins()
    {
        QCOMPARE(defaultAsrThreads(4), 1);
        QCOMPARE(defaultAsrThreads(8), 2);
        QCOMPARE(defaultAsrThreads(32), 2);
        for (const int chosen : {0, 1, 3}) {
            if (chosen) settings.setValue("asr/threads", chosen);
            else settings.remove("asr/threads");
            settings.sync();
            Factory factory;
            auto *backend = factory.next.get();
            SubtitleService service;
            service.setBackendFactory(&factory);
            auto tap = service.beginRecording(dir.filePath("threads.mp4").toStdString());
            QVERIFY(tap);
            feed(*tap, 0);
            QTRY_VERIFY_WITH_TIMEOUT(backend->accepts.load() > 0, 5000);
            QCOMPARE(backend->request.threads, chosen ? chosen : defaultAsrThreads(QThread::idealThreadCount()));
            service.cancelCurrent();
            QTRY_COMPARE_WITH_TIMEOUT(service.state(), QStringLiteral("idle"), 5000);
        }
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

    void session_obs_nonstream_final_updates_current_split()
    {
        Fixture fixture;
        fixture.start();
        fixture.fake->finalOnAccept = true;
        feed(*fixture.tap, 0);
        QTRY_VERIFY_WITH_TIMEOUT(fixture.lines.contains("final|"), 5000);

        fixture.tap->markSplice();
        QTRY_COMPARE_WITH_TIMEOUT(fixture.lines.last(), QStringLiteral("|"), 5000);
        fixture.end(false);
        QTRY_COMPARE_WITH_TIMEOUT(fixture.failure, int(ErrorCode::JobCancelled), 5000);
    }

    void obs_vad_final_updates_current_line_and_clears_on_splice()
    {
        Factory factory;
        factory.next->finalOnAccept = true;
        SubtitleService service;
        service.setBackendFactory(&factory);
        QSignalSpy lineChanged(&service, &SubtitleService::currentLineChanged);
        auto tap = service.beginRecording(dir.filePath("vad-live.mp4").toStdString());
        QVERIFY(tap);

        feed(*tap, 0);
        QTRY_VERIFY_WITH_TIMEOUT(!service.currentLine().isEmpty(), 5000);
        QVERIFY(!lineChanged.isEmpty());
        QCOMPARE(service.currentLine(), service.currentConfirmed() + service.currentTentative());

        tap->markSplice();
        QTRY_COMPARE_WITH_TIMEOUT(service.currentLine(), QString{}, 5000);
        QVERIFY(lineChanged.size() >= 2);
        service.endRecording(false);
        QTRY_COMPARE_WITH_TIMEOUT(service.state(), QStringLiteral("idle"), 5000);
    }

    void obs_vad_final_current_line_clears_on_end_failure_and_cancel()
    {
        for (const auto action : {0, 1, 2}) {
            Factory factory;
            auto *backend = factory.next.get();
            backend->finalOnAccept = true;
            SubtitleService service;
            service.setBackendFactory(&factory);
            auto tap = service.beginRecording(dir.filePath(QStringLiteral("vad-%1.mp4").arg(action)).toStdString());
            QVERIFY(tap);
            feed(*tap, 0);
            QTRY_VERIFY_WITH_TIMEOUT(!service.currentLine().isEmpty(), 5000);

            if (action == 0) {
                service.endRecording(true);
                QTRY_COMPARE_WITH_TIMEOUT(service.currentLine(), QString{}, 5000);
                QTRY_COMPARE_WITH_TIMEOUT(service.state(), QStringLiteral("done"), 5000);
            } else if (action == 1) {
                backend->acceptStatus = Status::error(ErrorCode::EngineRecognizeFailed);
                feed(*tap, 500);
                QTRY_COMPARE_WITH_TIMEOUT(service.state(), QStringLiteral("failed"), 5000);
                QCOMPARE(service.currentLine(), QString{});
            } else {
                service.cancelCurrent();
                QTRY_COMPARE_WITH_TIMEOUT(service.currentLine(), QString{}, 5000);
                QTRY_COMPARE_WITH_TIMEOUT(service.state(), QStringLiteral("idle"), 5000);
            }
        }

    }

    void obs_late_final_after_end_is_not_published()
    {
        Factory factory;
        auto *backend = factory.next.get();
        backend->finalOnAccept = true;
        backend->hold = true;
        SubtitleService service;
        service.setBackendFactory(&factory);
        bool recording = true;
        bool sawLine = false;
        int nonEmptyNotifications = 0;
        connect(&service, &SubtitleService::currentLineChanged, &service, [&] {
            if (!service.currentLine().isEmpty()) {
                ++nonEmptyNotifications;
                if (recording) sawLine = true;
            }
        });

        auto tap = service.beginRecording(dir.filePath("vad-late-final.mp4").toStdString());
        QVERIFY(tap);
        feed(*tap, 0);
        QTRY_VERIFY_WITH_TIMEOUT(backend->accepts.load() > 0, 5000);
        recording = false;
        service.endRecording(false);
        backend->hold = false;
        QTRY_COMPARE_WITH_TIMEOUT(service.state(), QStringLiteral("idle"), 5000);
        QCOMPARE(service.currentLine(), QString{});
        QCOMPARE(nonEmptyNotifications, 0);
        QVERIFY(!sawLine);
        const bool noFinalDuringLive = !sawLine && nonEmptyNotifications == 0;
        QVERIFY(noFinalDuringLive);
    }

    void obs_live_final_is_observed_within_one_tick()
    {
        Factory factory;
        factory.next->finalOnAccept = true;
        SubtitleService service;
        service.setBackendFactory(&factory);
        bool sawLine = false;
        connect(&service, &SubtitleService::currentLineChanged, &service, [&] {
            if (!service.currentLine().isEmpty()) sawLine = true;
        });

        auto tap = service.beginRecording(dir.filePath("vad-live-observed.mp4").toStdString());
        QVERIFY(tap);
        QElapsedTimer elapsed;
        elapsed.start();
        feed(*tap, 0);
        constexpr int maxLiveObservationMs = 250 + 100;
        QTRY_VERIFY_WITH_TIMEOUT(sawLine, maxLiveObservationMs);
        QVERIFY(elapsed.elapsed() <= maxLiveObservationMs);
        QVERIFY(!service.currentLine().isEmpty());
        service.cancelCurrent();
        QTRY_COMPARE_WITH_TIMEOUT(service.state(), QStringLiteral("idle"), 5000);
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
            QTRY_VERIFY(fixture.states.contains("finishing"));
            QTRY_COMPARE(fixture.states.last(), "done");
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

    void service_obs_engine_preflight()
    {
        qputenv("SUBREC_TEST_ASR_EXE", ASR_EXE); // present, and still never used
        qputenv("SUBREC_TEST_ASR_FAKE", "rtf=0.01");
        settings.setValue("asr/pipeline", "obs");
        settings.sync();
        HostLaunchSpy spy;
        QTemporaryDir layout;
        const auto folder = layout.filePath("asr");
        DefaultAsrBackendFactory factory(std::filesystem::u8path(folder.toStdString()));
        for (bool directory : {false, true}) {
            if (directory) QVERIFY(QDir().mkdir(folder));
            SubtitleService service;
            service.setBackendFactory(&factory);
            for (int attempt = 0; attempt < 2; ++attempt) {
                if (attempt) service.reloadSettings();
                QVERIFY(!service.available());
                QCOMPARE(service.state(), "unavailable");
                QVERIFY(!service.beginRecording(layout.filePath("missing.mp4").toStdString()));
                QVERIFY(service.currentJobVideoPath().isEmpty());
            }
        }
        QVERIFY(QDir(layout.path()).entryList({"*.subtitle.wav"}).isEmpty());
        QCOMPARE(spy.starts.load(), 0);
#ifdef Q_OS_WIN
        QFile engine(folder + "/subrec_asr_engine.dll");
#elif defined(Q_OS_MACOS)
        QFile engine(folder + "/libsubrec_asr_engine.dylib");
#else
        QFile engine(folder + "/libsubrec_asr_engine.so");
#endif
        QVERIFY(engine.open(QIODevice::WriteOnly));
        engine.close();
        SubtitleService service;
        service.setBackendFactory(&factory);
        QVERIFY(service.available());
        QCOMPARE(service.state(), "idle");
        QVERIFY(engine.remove());
        service.reloadSettings();
        QVERIFY(!service.available());
        QCOMPARE(service.state(), "unavailable");
    }

#if SUBREC_LEGACY_SUBTITLE
    void service_pipeline_compatibility_defaults()
    {
        HostLaunchSpy spy;
        {
            SubtitleService service;
            QVERIFY(!service.available());
            QCOMPARE(service.state(), "unavailable");
            QVERIFY(!service.beginRecording(dir.filePath("no-factory.mp4").toStdString()));
        }
        QCOMPARE(spy.starts.load(), 0);
        qputenv("SUBREC_TEST_ASR_EXE", ASR_EXE);
        qputenv("SUBREC_TEST_ASR_FAKE", "rtf=0.01");
        settings.setValue("asr/engineId", "fake");
        settings.sync();
        SubtitleService service;
        QVERIFY(service.available());
        auto tap = service.beginRecording(dir.filePath("compat.mp4").toStdString());
        QVERIFY(tap);
        feed(*tap, 0);
        QTRY_VERIFY(QFileInfo::exists(dir.filePath("compat.subtitle.wav")));
        service.endRecording(true);
        QTRY_COMPARE(service.state(), "done");
        QVERIFY(spy.starts > 0);
        settings.setValue("asr/pipeline", "obs");
        settings.sync();
        service.reloadSettings();
        QVERIFY(!service.available());
        QCOMPARE(service.state(), "unavailable");
        QVERIFY(!service.beginRecording(dir.filePath("no-fallback.mp4").toStdString()));
    }
#endif

    void service_shutdown_while_finishing() { checkRecovery(Exit::Timeout); }
    void service_backend_failure_preserves_part() { checkRecovery(Exit::Failure); }
    void service_cancel_preserves_part() { checkRecovery(Exit::Cancel); }

    void service_shutdown_drains_recording()
    {
        Factory factory;
        SubtitleService service;
        service.setBackendFactory(&factory);
        auto tap = service.beginRecording(dir.filePath("active.mp4").toStdString());
        QVERIFY(tap);
        feed(*tap, 0);
        tap->markSplice();
        feed(*tap, 500);
        service.shutdown(1500);
        QTRY_COMPARE(service.lastError(), QStringLiteral("字幕未完成，已保存恢复数据"));
        QCOMPARE(service.state(), "failed");
        QCOMPARE(tap->backlogSamples(), 0);
        QCOMPARE(serviceDiagnostics(&service).fed16k, 16000);
        const auto saved = cues(dir.filePath("active.srt.part"));
        QCOMPARE(saved.size(), size_t(2));
        QCOMPARE(saved.back().endMs, 1000);
        QVERIFY(!QFileInfo::exists(dir.filePath("active.srt")));
    }

    void session_dropped_ranges_logged()
    {
        settings.setValue("asr/maxLagMs", 0);
        settings.setValue("asr/keepMs", -10);
        settings.sync();
        Factory factory;
        auto *backend = factory.next.get();
        backend->hold = true;
        QTest::ignoreMessage(QtWarningMsg, "[SubDiag:obs] clamped maxLagMs= 1000 keepMs= 200");
        SubtitleService service;
        service.setBackendFactory(&factory);
        auto tap = service.beginRecording(dir.filePath("lag.mp4").toStdString());
        QVERIFY(tap);
        QTest::ignoreMessage(QtInfoMsg, "[SubDiag:obs] job=1 dropped begin16k=0 end16k=20790 archived=1 archive=0");
        feed(*tap, 0, 1500);
        QTRY_COMPARE(service.state(), "lagging");
        QCOMPARE(service.degradeLevel(), 0);
        QCOMPARE(service.degradeReason(), QStringLiteral("识别跟不上，已跳过部分音频"));
        service.restoreLive();
        QCOMPARE(serviceDiagnostics(&service).lagDropEvents, uint64_t(1));
        QCOMPARE(serviceDiagnostics(&service).lagDroppedSamples16k, uint64_t(20790));
        QCOMPARE(service.state(), "lagging");
        backend->hold = false;
        QCOMPARE(service.state(), "lagging");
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

    void session_pts_gap_is_not_lag()
    {
        settings.setValue("asr/maxLagMs", 10000);
        settings.setValue("asr/keepMs", 9999);
        settings.sync();
        Factory factory;
        SubtitleService service;
        service.setBackendFactory(&factory);
        QStringList states;
        connect(&service, &SubtitleService::changed, this, [&] { states << service.state(); });
        auto tap = service.beginRecording(dir.filePath("gap.mp4").toStdString());
        QVERIFY(tap);
        feed(*tap, 12000, 1);
        QTRY_VERIFY(serviceDiagnostics(&service).fed16k >= 159000);
        QVERIFY(service.degradeReason().isEmpty());
        service.endRecording(true);
        QTRY_COMPARE(service.state(), "done");
        QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
        QTest::qWait(0);
        QVERIFY(!states.contains("lagging"));
        const auto snapshot = serviceDiagnostics(&service);
        QVERIFY(snapshot.received16k >= 191000);
        QCOMPARE(snapshot.lagDropEvents, uint64_t(0));
        QCOMPARE(snapshot.lagDroppedSamples16k, uint64_t(0));
        QCOMPARE(snapshot.splices, uint64_t(0));
    }

    void session_obs_tick_excludes_pts_gap_from_drop_metrics()
    {
        settings.setValue("asr/maxLagMs", 10000);
        settings.setValue("asr/keepMs", 9999);
        settings.sync();
        ObsTickCapture capture;
        Factory factory;
        SubtitleService service;
        service.setBackendFactory(&factory);
        auto tap = service.beginRecording(dir.filePath("gap-tick.mp4").toStdString());
        QVERIFY(tap);
        feed(*tap, 12000, 1);
        QTRY_VERIFY(serviceDiagnostics(&service).fed16k >= 159000);
        service.endRecording(true);
        QTRY_COMPARE(service.state(), "done");

        const auto lines = capture.snapshot();
        QVERIFY(!lines.isEmpty());
        bool sawDone = false;
        for (const auto &line : lines) {
            if (!line.contains("state= done")) continue;
            sawDone = true;
            QVERIFY(line.contains("lagDropEvents= 0"));
            QVERIFY(line.contains("lagDroppedSamples16k= 0"));
        }
        QVERIFY(sawDone);
    }

    void session_drop_boundary_and_finalize_context()
    {
        Fixture fixture;
        SubtitleSessionDeps deps;
        deps.lag.maxLagMs = 1000;
        deps.lag.keepMs = 900;
        auto finalizer = std::make_unique<Finalizer>();
        auto observed = finalizer->observed.get_future();
        deps.finalizer = std::move(finalizer);
        fixture.start(std::move(deps));
        feed(*fixture.tap, 0);
        QTRY_COMPARE(fixture.fed.load(), 7990);
        feed(*fixture.tap, 500, 1100);
        QTRY_COMPARE(fixture.fed.load(), 22390);
        QTRY_VERIFY(fixture.states.contains("lagging"));
        fixture.clock.now = 2999;
        fixture.tap->markSplice();
        QTRY_COMPARE(fixture.splices.load(), uint64_t(1));
        QTRY_COMPARE(fixture.states.last(), "lagging");
        fixture.clock.now = 3000;
        QTRY_COMPARE(fixture.states.last(), "live");
        feed(*fixture.tap, 1600);
        fixture.end();
        QTRY_COMPARE(fixture.finished, fixture.srt);
        QVERIFY(observed.wait_for(std::chrono::seconds(0)) == std::future_status::ready);
        const auto context = observed.get();
        QVERIFY(context.mp4Finalized);
        QCOMPARE(context.total16k, 33600);
        QCOMPARE(context.boundaries16k, std::vector<int64_t>{25600});
        QCOMPARE(context.dropped.size(), size_t(1));
        const auto &drop = context.dropped.front();
        QVERIFY(drop.archived);
        QCOMPARE(drop.begin16k, 7990);
        QCOMPARE(drop.end16k, 11190);
        const auto result = cues(fixture.srt);
        QCOMPARE(result.size(), size_t(3));
        QCOMPARE(result[0].endMs, asrSamplesToMs(drop.begin16k));
        QCOMPARE(result[1].beginMs, asrSamplesToMs(drop.end16k));
        QCOMPARE(result[1].endMs, 1600);
        QCOMPARE(result[2].beginMs, 1600);
    }

    void session_pts_gap_followed_by_lag_drops_are_classified()
    {
        DiagnosticCapture diagnostics;
        Fixture fixture;
        SubtitleSessionDeps deps;
        deps.lag.maxLagMs = 1000;
        deps.lag.keepMs = 200;
        auto finalizer = std::make_unique<ContextFinalizer>();
        auto observed = finalizer->observed.get_future();
        deps.finalizer = std::move(finalizer);
        fixture.start(std::move(deps));

        feed(*fixture.tap, 0, 300);
        QTRY_VERIFY(fixture.fake && fixture.fake->accepts.load() > 0);
        feed(*fixture.tap, 300, 200);
        feed(*fixture.tap, 3000, 1500);
        QTest::qWait(50);
        fixture.fake->hold = false;

        QTRY_VERIFY(fixture.lagDropEvents.load() == 2);
        QTRY_VERIFY(fixture.states.contains("lagging"));
        const auto countLines = [&diagnostics](const QString &needle) {
            int count = 0;
            for (const auto &line : diagnostics.snapshot()) count += line.contains(needle) ? 1 : 0;
            return count;
        };
        QTRY_VERIFY(countLines(" gap ") == 1);
        QTRY_VERIFY(countLines(" dropped ") == 2);

        fixture.end();
        QTRY_COMPARE(fixture.finished, fixture.srt);
        QVERIFY(observed.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
        const auto context = observed.get();
        QCOMPARE(context.dropped.size(), size_t(3));
        for (const auto &drop : context.dropped) QVERIFY(drop.archived);
    }

    void session_auxiliary_write_failures()
    {
        Fixture fixture;
        QVERIFY(QDir().mkdir(fixture.dir.filePath("record.subrec.json.tmp")));
        SubtitleSessionDeps deps;
        deps.archive = std::make_unique<FailedArchive>();
        QTest::ignoreMessage(QtWarningMsg, "[SubDiag:obs] job= 1 archive begin failed code= 220");
        QTest::ignoreMessage(QtWarningMsg, "[SubDiag:obs] job= 1 sidecar write failed code= 502");
        fixture.start(std::move(deps));
        feed(*fixture.tap, 0);
        fixture.end();
        QTRY_COMPARE(fixture.finished, fixture.srt);
        QCOMPARE(fixture.failure, 0);
        QCOMPARE(cues(fixture.srt).size(), size_t(1));
        QVERIFY(!QFileInfo::exists(fixture.part));
    }

    void session_progress_throttled()
    {
        Fixture fixture;
        fixture.start();
        QTRY_VERIFY(!fixture.states.empty());
        fixture.states.clear();
        QTest::qWait(1100);
        QVERIFY(fixture.states.size() >= 2 && fixture.states.size() <= 5);
        fixture.end();
        QTRY_COMPARE(fixture.finished, fixture.srt);
    }

    void session_obs_tick_diagnostics()
    {
        ObsTickCapture capture;
        Fixture fixture;
        fixture.start();
        QTest::qWait(2200);
        const auto beforeEnd = capture.snapshot();
        QVERIFY(beforeEnd.size() >= 2);

        fixture.end();
        QTRY_COMPARE_WITH_TIMEOUT(fixture.finished, fixture.srt, 5000);
        const auto lines = capture.snapshot();
        QVERIFY(lines.size() >= 3);
        const QStringList fields{
            "utcMs=", "job=", "state=", "lagSec=", "rtfEwma=", "received16k=", "fed16k=",
            "backlogSamples48k=", "splices=", "lagDropEvents=", "lagDroppedSamples16k=",
            "tapEmergencyDrops=", "tapMaxPushNs=", "tapDroppedBlocks=", "tapPushed="};
        for (const auto &line : lines)
            for (const auto &field : fields) QVERIFY2(line.contains(field), qPrintable(field));

        QRegularExpression utcPattern("utcMs=\\s*(\\d+)");
        QVector<qint64> utc;
        for (const auto &line : beforeEnd) {
            const auto match = utcPattern.match(line);
            if (match.hasMatch()) utc.push_back(match.captured(1).toLongLong());
        }
        int approximatelyOneHz = 0;
        for (int index = 1; index < utc.size(); ++index) {
            const auto delta = utc[index] - utc[index - 1];
            if (delta >= 700 && delta <= 1400) ++approximatelyOneHz;
        }
        QVERIFY(approximatelyOneHz >= 1);
    }

#if SUBREC_LEGACY_SUBTITLE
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
        settings.setValue("asr/draft", "rolling");
        settings.sync();
        service.setEngineRequestProvider([](const QString &) {
            EngineRequest request;
            request.engineId = "fake";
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
#else
    void service_without_the_old_pipeline_uses_obs()
    {
        settings.setValue("asr/pipeline", "legacy");
        settings.sync();
        Factory factory;
        SubtitleService service;
        service.setBackendFactory(&factory);
        auto tap = service.beginRecording(dir.filePath("obs.mp4").toStdString());
        QVERIFY(tap);
        feed(*tap, 0);
        QTRY_VERIFY(serviceDiagnostics(&service).fed16k > 0);
        service.endRecording(true);
        QTRY_COMPARE(service.state(), "done");
        QVERIFY(!QFileInfo::exists(dir.filePath("obs.subtitle.wav")));
    }
#endif
};

QTEST_GUILESS_MAIN(SessionTests)
#include "session_tests.moc"
