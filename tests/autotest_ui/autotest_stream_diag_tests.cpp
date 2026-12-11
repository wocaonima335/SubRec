#include "capture/autotest_stream_diag.h"
#include "capture/autotest_ui_policy.h"

#include <QFile>
#include <QTemporaryDir>
#include <QtTest>
#include <limits>

using namespace capture::test;

class AutoTestStreamDiagTests : public QObject {
    Q_OBJECT
private slots:
    void metrics() {
        QCOMPARE(streamDiagLog({}), QByteArray("[SubDiag:stream] streamN=0 streamLagMax=0 "
            "streamRevisions=0 streamFallbackReason=\"\" streamKills=0"));
        const StreamDiagMetrics d{12, 0.25, 3, QStringLiteral("回退 \"load\"\n\\路径"), 1};
        QCOMPARE(streamDiagLog(d), QByteArray("[SubDiag:stream] streamN=12 streamLagMax=0.25 "
            "streamRevisions=3 streamFallbackReason=") + streamJsonString(d.streamFallbackReason) + " streamKills=1");
        QCOMPARE(QJsonDocument::fromJson("[" + streamJsonString(d.streamFallbackReason) + "]")
            .array().at(0).toString(), d.streamFallbackReason);
        StreamDiagMetrics large;
        large.streamN = (std::numeric_limits<uint64_t>::max)();
        QVERIFY(streamDiagLog(large).contains("streamN=18446744073709551615 "));
    }

    void splitting() {
        StreamDisplayRecorder recorder;
        recorder.observe({}, 0);
        recorder.observe(QStringLiteral("今天"), 100);
        recorder.observe(QStringLiteral("今天"), 150);
        recorder.observe(QStringLiteral("今天好"), 200);
        recorder.observe(QStringLiteral("今日好"), 300);
        recorder.observe(QStringLiteral("今日"), 350);
        recorder.observe({}, 400);
        recorder.observe({}, 450);
        recorder.observe(QStringLiteral("下句"), 500);
        recorder.observe(QStringLiteral("下句继续"), 600);
        recorder.finish(700);
        const auto &rows = recorder.rows();
        QCOMPARE(rows.size(), size_t(4));
        const qint64 begins[] = {100, 300, 350, 500};
        const qint64 ends[] = {300, 350, 400, 700};
        const QStringList texts{QStringLiteral("今天好"), QStringLiteral("今日好"),
                                QStringLiteral("今日"), QStringLiteral("下句继续")};
        for (int i = 0; i < 4; ++i) {
            QCOMPARE(rows[size_t(i)].utt, i + 1);
            QCOMPARE(rows[size_t(i)].beginMs, begins[i]);
            QCOMPARE(rows[size_t(i)].endMs, ends[i]);
            QCOMPARE(rows[size_t(i)].disp, texts[i]);
        }
    }

    void time_boundaries() {
        StreamDisplayRecorder empty;
        empty.finish(100);
        QVERIFY(empty.rows().empty());
        StreamDisplayRecorder recorder;
        recorder.observe(QStringLiteral("一"), -5);
        recorder.observe(QStringLiteral("一二"), 20);
        recorder.observe(QStringLiteral("替换"), 10);
        recorder.finish(15);
        recorder.finish(100);
        recorder.observe(QStringLiteral("收尾后不再记录"), 200);
        QCOMPARE(recorder.rows().size(), size_t(2));
        QCOMPARE(recorder.rows()[0].beginMs, qint64(0));
        QCOMPARE(recorder.rows()[0].endMs, qint64(20));
        QCOMPARE(recorder.rows()[1].beginMs, qint64(20));
        QCOMPARE(recorder.rows()[1].endMs, qint64(20));
    }

    void final_matching() {
        const std::vector<StreamFinalCue> cues{{200, 400, QStringLiteral("后句")},
            {0, 150, QStringLiteral("前句")}, {400, 500, QStringLiteral("边界不重叠")},
            {160, 170, {}}, {170, 170, QStringLiteral("无区间")}};
        const auto matched = streamMatchFinal({1, 100, 400, {}}, cues);
        QVERIFY(matched.has_value());
        QCOMPARE(*matched, QStringLiteral("前句 后句"));
        QVERIFY(!streamMatchFinal({1, 500, 600, {}}, cues));
        QVERIFY(!streamMatchFinal({1, 100, 100, {}}, cues));
        QVERIFY(!streamMatchFinal({1, 100, 400, {}}, {}));
        QCOMPARE(*streamMatchFinal({1, 150, 201, {}}, cues), QStringLiteral("后句"));
    }

    void json_and_log() {
        const QString text = QStringLiteral("中文😀\"引号\"\\路径\n\r\t") + QChar(1);
        const auto row = streamUttObject({1, 250, 1800, text}, {}, text);
        const auto jsonl = streamUttJsonl(row);
        QCOMPARE(jsonl.count('\n'), 1);
        QVERIFY(jsonl.contains(QStringLiteral("中文😀").toUtf8()));
        QCOMPARE(QJsonDocument::fromJson(jsonl).object(), row);
        const auto log = streamUttLog(row);
        QVERIFY(log.startsWith("[SubDiag:streamUtt] "));
        QCOMPARE(QJsonDocument::fromJson(log.mid(QByteArray("[SubDiag:streamUtt] ").size())).object(), row);
        QCOMPARE(row.value(QStringLiteral("disp")).toString(), text);
        const auto unmatched = streamUttObject({2, 2000, 2500, text}, {}, std::nullopt);
        QVERIFY(unmatched.value(QStringLiteral("final")).isNull());
        QVERIFY(streamUttLog(unmatched).contains("no_overlapping_final_srt_cue"));
        QVERIFY(!streamUttJsonl(unmatched).contains("final_note"));
    }

    void environment_and_ui() {
        QProcessEnvironment env;
        auto options = streamDiagOptions(env);
        QVERIFY(options.jsonlPath.isEmpty());
        QCOMPARE(options.clip, QStringLiteral("autotest"));
        QCOMPARE(options.category, QStringLiteral("zh"));
        env.insert(QStringLiteral("SUBREC_AUTOTEST_STREAM_JSONL"), QStringLiteral("输出.jsonl"));
        env.insert(QStringLiteral("SUBREC_AUTOTEST_CLIP"), QStringLiteral("片段1"));
        env.insert(QStringLiteral("SUBREC_AUTOTEST_CATEGORY"), QStringLiteral("mix"));
        options = streamDiagOptions(env);
        QCOMPARE(options.jsonlPath, QStringLiteral("输出.jsonl"));
        QCOMPARE(options.clip, QStringLiteral("片段1"));
        QCOMPARE(options.category, QStringLiteral("mix"));
        // 诊断变量不参与新旧 UI 选择，旧默认与精确的 new 开关保持原义。
        QVERIFY(!decideAutoTestUi(true, true, false, env.value(QStringLiteral("SUBREC_AUTOTEST_UI"))).useNewUi);
        env.insert(QStringLiteral("SUBREC_AUTOTEST_UI"), QStringLiteral("new"));
        QVERIFY(decideAutoTestUi(true, true, false, env.value(QStringLiteral("SUBREC_AUTOTEST_UI"))).useNewUi);
        env.insert(QStringLiteral("SUBREC_AUTOTEST_CLIP"), QStringLiteral(" "));
        env.insert(QStringLiteral("SUBREC_AUTOTEST_CATEGORY"), QStringLiteral("invalid"));
        QCOMPARE(streamDiagOptions(env).clip, QStringLiteral("autotest"));
        QCOMPARE(streamDiagOptions(env).category, QStringLiteral("zh"));
        env.insert(QStringLiteral("SUBREC_AUTOTEST_CATEGORY"), QStringLiteral("en"));
        QCOMPARE(streamDiagOptions(env).category, QStringLiteral("en"));
        QCOMPARE(streamDiagOptions().jsonlPath, qEnvironmentVariable("SUBREC_AUTOTEST_STREAM_JSONL"));
    }

    void optional_export() {
        const auto row = streamUttObject({1, 0, 100, QStringLiteral("中文")}, {}, QStringLiteral("中文"));
        QVERIFY(writeStreamJsonl({}, {row}).isEmpty());
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto path = dir.filePath(QStringLiteral("输出.jsonl"));
        QVERIFY(writeStreamJsonl(path, {row, row}).isEmpty());
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), streamUttJsonl(row) + streamUttJsonl(row));
        file.close();
        QVERIFY(!writeStreamJsonl(dir.filePath(QStringLiteral("missing/out.jsonl")), {row}).isEmpty());
    }
};

QTEST_GUILESS_MAIN(AutoTestStreamDiagTests)
#include "autotest_stream_diag_tests.moc"
