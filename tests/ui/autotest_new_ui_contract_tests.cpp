#include "capture/autotest_ui_adapter.h"
#include "ui/backend/recorder_view.h"
#include "ui/backend/recording_library.h"
#include "ui/backend/settings_store.h"

#include <QApplication>
#include <QQmlApplicationEngine>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>
#include <QtQml/qqmlextensionplugin.h>

Q_IMPORT_QML_PLUGIN(SubRec_UiPlugin)

// Match the GLPreview registration used by main without linking FFGLItem or
// allocating a real OpenGL context/capture device.
class AutoTestFakeGLView : public QQuickItem {
    Q_OBJECT
    Q_PROPERTY(bool keepRatio MEMBER keepRatio_)
public:
    using QQuickItem::QQuickItem;
private:
    bool keepRatio_ = false;
};

class AutoTestFakeRecorder : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString captureState READ captureState NOTIFY captureStateChanged)
    Q_PROPERTY(QString captureError READ captureError NOTIFY captureErrorChanged)
    Q_PROPERTY(QString captureRemediation READ captureRemediation NOTIFY captureErrorChanged)
    Q_PROPERTY(bool canStartCapture READ canStartCapture CONSTANT)
public:
    QString captureState() const { return state_; }
    QString captureError() const { return error_; }
    QString captureRemediation() const { return remediation_; }
    bool canStartCapture() const { return true; }
    int clears = 0;
    int refreshes = 0;

    void setState(const QString &value)
    {
        state_ = value;
        emit captureStateChanged();
    }
    void setError(const QString &value, const QString &remediation = {})
    {
        error_ = value;
        remediation_ = remediation;
        emit captureErrorChanged();
    }
    Q_INVOKABLE void clearCaptureError()
    {
        ++clears;
        setError({});
    }
    Q_INVOKABLE void refreshCaptureDevices()
    {
        ++refreshes;
        clearCaptureError();
    }
signals:
    void captureStateChanged();
    void captureErrorChanged();
private:
    QString state_ = QStringLiteral("Idle");
    QString error_;
    QString remediation_;
};

class AutoTestNewUiContractTests : public QObject {
    Q_OBJECT
private slots:
    void cleanup()
    {
        subrec::ui::setUiSettingsIniPath({});
    }

    void windowContract_data()
    {
        QTest::addColumn<bool>("autoTest");
        QTest::newRow("normal-ui-defaults") << false;
        QTest::newRow("autotest-new-ui") << true;
    }

    void windowContract()
    {
        QFETCH(bool, autoTest);
        using namespace subrec::ui;
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        setUiSettingsIniPath(directory.filePath(QStringLiteral("ui.ini")));
        {
            const auto settings = openUiSettings();
            settings->setValue(QStringLiteral("output/dir"), directory.path());
        }
        AutoTestFakeRecorder fake;
        fake.setProperty("outputPath", directory.path());
        fake.setProperty("outputFileName", QStringLiteral("unused.mp4"));
        RecorderView recorder(nullptr);
        recorder.attach(&fake, {});
        RecorderView::setInstance(&recorder);
        RecordingLibrary library(nullptr);
        library.setFolder(directory.path());
        RecordingLibrary::setInstance(&library);

        // These owners outlive the engine, exactly as in main.cpp. Other
        // singletons use the existing engine-owned, unattached test fallback.
        QQmlApplicationEngine engine;
        if (autoTest)
            engine.setInitialProperties({{QStringLiteral("autoTestMode"), true}});
        engine.loadFromModule("SubRec.Ui", "AppWindow");
        QCOMPARE(engine.rootObjects().size(), 1);
        QObject *root = engine.rootObjects().first();
        QVERIFY(qobject_cast<QQuickWindow *>(root));
        QCOMPARE(root->property("autoTestMode").toBool(), autoTest);
        QCOMPARE(engine.singletonInstance<RecorderView *>("SubRec.Ui", "RecorderView"), &recorder);

        // Exactly the lookup used by runAutoScenario and PreviewBridge wiring.
        auto *preview = root->findChild<QObject *>(QStringLiteral("previewView"),
                                                  Qt::FindChildrenRecursively);
        QVERIFY(preview);
        QVERIFY(qobject_cast<AutoTestFakeGLView *>(preview));
        QCOMPARE(root->findChildren<QObject *>(QStringLiteral("previewView")).size(), 1);
        auto *dialog = root->findChild<QObject *>(QStringLiteral("folderDialog"));
        QVERIFY(dialog);
        QCOMPARE(root->findChildren<QObject *>(QStringLiteral("folderDialog")).size(), 1);

        for (const char *signature : {"startRecording()", "stopRecording()", "pauseRecording()",
                                     "readyRecording()", "openScreen()", "openCamera()",
                                     "openSystemAudio()", "openMicrophone()"}) {
            QVERIFY2(root->metaObject()->indexOfSignal(signature) >= 0, signature);
        }
        QSignalSpy systemAudio(root, SIGNAL(openSystemAudio()));
        QSignalSpy microphone(root, SIGNAL(openMicrophone()));
        QVERIFY(systemAudio.isValid());
        QVERIFY(microphone.isValid());
        QVERIFY(QMetaObject::invokeMethod(root, "openSystemAudio"));
        QVERIFY(QMetaObject::invokeMethod(root, "openMicrophone"));
        QCOMPARE(systemAudio.count(), 1);
        QCOMPARE(microphone.count(), 1);

        const char *shortcuts[] = {
            "autoTestShortcutRecord", "autoTestShortcutPause", "autoTestShortcutRecordPage",
            "autoTestShortcutLibraryPage", "autoTestShortcutSettingsPage"
        };
        for (const char *name : shortcuts) {
            auto *shortcut = root->findChild<QObject *>(QString::fromLatin1(name));
            QVERIFY2(shortcut, name);
            QCOMPARE(shortcut->property("enabled").toBool(), !autoTest);
        }

        auto *banner = root->findChild<QObject *>(QStringLiteral("captureErrorBanner"));
        auto *dismiss = root->findChild<QObject *>(QStringLiteral("dismissCaptureError"));
        if (autoTest) {
            QVERIFY(banner);
            QVERIFY(dismiss);
            QCOMPARE(root->findChildren<QObject *>(QStringLiteral("captureErrorBanner")).size(), 1);
            QCOMPARE(root->findChildren<QObject *>(QStringLiteral("dismissCaptureError")).size(), 1);
            QVERIFY(!banner->property("visible").toBool());
            fake.setError(QStringLiteral("ui_probe close"), QStringLiteral("Dismiss this error"));
            // The original ui_probe checks these synchronously, not after a
            // synthetic wait or a forced capture-state transition.
            QVERIFY(banner->property("visible").toBool());
            QVERIFY(QMetaObject::invokeMethod(dismiss, "click"));
            QCOMPARE(fake.clears, 1);
            QVERIFY(fake.captureError().isEmpty());
            QVERIFY(!banner->property("visible").toBool());
            fake.setError(QStringLiteral("ui_probe refresh"));
            fake.refreshCaptureDevices();
            QCOMPARE(fake.refreshes, 1);
            QVERIFY(fake.captureError().isEmpty());
            QVERIFY(!banner->property("visible").toBool());
        } else {
            QVERIFY(!banner);
            QVERIFY(!dismiss);
        }

        // Native UI remains state-driven, distinct from the compatibility
        // surface. No dismiss control or changed visibility rule is invented.
        auto *nativeOverlay = root->findChild<QObject *>(QStringLiteral("nativeCaptureErrorOverlay"));
        auto *nativeState = root->findChild<QObject *>(QStringLiteral("nativeCaptureErrorState"));
        QVERIFY(nativeOverlay);
        QVERIFY(nativeState);
        fake.setError(QStringLiteral("native failure"));
        QVERIFY(!nativeOverlay->property("visible").toBool());
        fake.setState(QStringLiteral("Failed"));
        QVERIFY(nativeOverlay->property("visible").toBool());
        QCOMPARE(nativeState->property("body").toString(), fake.captureError());
        fake.setState(QStringLiteral("Idle"));
        fake.clearCaptureError();
        QVERIFY(!nativeOverlay->property("visible").toBool());
        if (!autoTest)
            QVERIFY(!root->findChild<QObject *>(QStringLiteral("captureErrorBanner")));

        QObject *navigation = engine.singletonInstance<QObject *>("SubRec.Ui", "Navigation");
        QVERIFY(navigation);
        // ui_probe uses this exact signature; the four page scenarios share
        // the adapter below so their typed int/QString legacy calls stay intact.
        QVERIFY(QMetaObject::invokeMethod(root, "handleSettingItemClick", Qt::DirectConnection,
            Q_ARG(QVariant, QVariant(1)), Q_ARG(QVariant, QVariant(QStringLiteral("settings")))));
        QCOMPARE(navigation->property("page").toString(), QStringLiteral("settings"));
        QVERIFY(QMetaObject::invokeMethod(dialog, "open"));
        QTRY_VERIFY(dialog->property("visible").toBool());
        QVERIFY(QMetaObject::invokeMethod(dialog, "close"));
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QVERIFY(capture::test::invokeAutoTestPage(root, 2, QStringLiteral("video-list")));
        QCOMPARE(navigation->property("page").toString(), QStringLiteral("library"));
        QVERIFY(capture::test::invokeAutoTestPage(root, 1, QStringLiteral("settings")));
        QCOMPARE(navigation->property("page").toString(), QStringLiteral("settings"));
        QVERIFY(capture::test::invokeAutoTestPage(root, 0, QStringLiteral("record")));
        QCOMPARE(navigation->property("page").toString(), QStringLiteral("record"));
        QVERIFY(!capture::test::invokeAutoTestPage(nullptr, 1, QStringLiteral("settings")));
    }
};

int main(int argc, char **argv)
{
    QCoreApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
    QApplication app(argc, argv);
    QQuickStyle::setStyle(QStringLiteral("Basic"));
    qmlRegisterType<AutoTestFakeGLView>("GLPreview", 1, 0, "GLView");
    AutoTestNewUiContractTests tests;
    return QTest::qExec(&tests, argc, argv);
}

#include "autotest_new_ui_contract_tests.moc"
