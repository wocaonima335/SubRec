#include "capture/autotest_subtitle.h"

#include <QTemporaryDir>
#include <QtTest>

class AutoTestSubtitleTests : public QObject {
    Q_OBJECT
    QTemporaryDir directory;
    const QString sidecar = directory.filePath("record.v1.subrec.json");
    capture::test::SubtitleOutput output;
    QProcessEnvironment env;
    QString why;

    static bool write(const QString &path, const QByteArray &bytes)
    {
        QFile file(path);
        return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
    }

    bool check(int expectSplices = 4)
    {
        return capture::test::autoTestSubtitleOutputCheck(output, expectSplices, &why, env);
    }

private slots:
    void init()
    {
        QVERIFY(directory.isValid());
        output = {"done", directory.filePath("record.v1.srt"), 4, false};
        env.clear();
        why = "stale reason";
        QFile::remove(output.srtPath + ".part");
        QVERIFY(write(output.srtPath, "1\n00:00:00,100 --> 00:00:01,000\nfirst\n\n"
                                      "2\n00:00:01,500 --> 00:00:02,500\nlast\n"));
        QVERIFY(write(sidecar, R"({"incomplete":false,"segments":[]})"));
    }

    void clean_done()
    {
        QVERIFY2(check(), qPrintable(why));
        QVERIFY(why.isEmpty());
        env.insert("SUBREC_AUTOTEST_EXPECT_SPLICES", "4");
        env.insert("SUBREC_AUTOTEST_SRT_MIN_END_MS", "2500");
        QVERIFY2(check(0), qPrintable(why));
    }

    void leftover_part()
    {
        QVERIFY(write(output.srtPath + ".part", {}));
        QVERIFY(!check());
        QVERIFY2(why.contains("record.v1.srt.part"), qPrintable(why));
    }

    void incomplete()
    {
        QVERIFY(write(sidecar, R"({"incomplete":true})"));
        QVERIFY(!check());
        QVERIFY2(why.contains("incomplete=true"), qPrintable(why));
    }

    void splice_mismatch()
    {
        output.splices = 3;
        QVERIFY(!check());
        QVERIFY2(why.contains("4 splices") && why.contains("got 3"), qPrintable(why));
        QVERIFY2(check(0), qPrintable(why));
        env.insert("SUBREC_AUTOTEST_EXPECT_SPLICES", "4");
        QVERIFY(!check(0));
        QVERIFY2(why.contains("EXPECT_SPLICES=4"), qPrintable(why));
    }

    void min_end_ms()
    {
        env.insert("SUBREC_AUTOTEST_SRT_MIN_END_MS", "2501");
        QVERIFY(!check());
        QVERIFY2(why.contains("SRT_MIN_END_MS=2501") && why.contains("2500 ms"), qPrintable(why));
    }

    void rec_l3()
    {
        capture::test::SubtitleAutoTestHistory history;
        history.observe("idle", 0, {});
        QVERIFY(!history.started);
        history.observe("live", 3, QStringLiteral("录完后生成"));
        QVERIFY(history.started && !history.recL3);
        history.observe("live", 3, QStringLiteral("优先保证录制流畅"));
        history.observe("lagging", 2, QStringLiteral("字幕正在追赶"));
        history.observe("done", 0, {});
        output.recL3 = history.recL3;
        QVERIFY2(check(), qPrintable(why));
        env.insert("SUBREC_AUTOTEST_FAIL_ON_REC_L3", "1");
        QVERIFY(!check());
        QVERIFY2(why.contains("FAIL_ON_REC_L3=1"), qPrintable(why));
    }

    void invalid_output()
    {
        output.state = "finishing";
        QVERIFY(!check());
        QVERIFY2(why.contains("finishing"), qPrintable(why));
        output.state = "done";
        QVERIFY(QFile::remove(sidecar));
        QVERIFY(!check());
        QVERIFY2(why.contains("sidecar"), qPrintable(why));
        for (const auto *invalid : {"bad json", "{}", R"({"incomplete":"false"})"}) {
            QVERIFY(write(sidecar, invalid));
            QVERIFY(!check());
            QVERIFY2(why.contains("incomplete"), qPrintable(why));
        }
        QVERIFY(write(sidecar, R"({"incomplete":false})"));
        QVERIFY(QFile::remove(output.srtPath));
        QVERIFY(!check());
        QVERIFY2(why.contains("SRT"), qPrintable(why));
        for (const auto *invalid : {"", "not an SRT"}) {
            QVERIFY(write(output.srtPath, invalid));
            QVERIFY(!check());
            QVERIFY2(why.contains("SRT"), qPrintable(why));
        }
    }
};

QTEST_GUILESS_MAIN(AutoTestSubtitleTests)
#include "autotest_subtitle_tests.moc"
