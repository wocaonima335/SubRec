#include <QtTest>
#include "ui/backend/floating_bar_view.h"
#include "ui/backend/model_catalog.h"
#include "ui/backend/recorder_view.h"
#include "ui/backend/settings_store.h"
#include "ui/backend/subtitle_view.h"
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QVariantList>
#include <QtQml/QQmlComponent>
#include <QtQml/QQmlContext>
#include <QtQml/QQmlEngine>
#include <QtQml/qqmlextensionplugin.h>
Q_IMPORT_QML_PLUGIN(SubRec_UiPlugin)
using namespace subrec::ui;

// Work package F (design-live-v2.md §6.2–6.3, §12): the live-subtitle UI — forwarded
// current-line / degrade properties, the badge degrade texts (录完后生成 / 恢复中), the two
// 录制中显示 switches, and the ModelCatalog acceptLicense → requestDownload order with the
// selected model locked against deletion while recording. Service/manager are stubbed the
// way subtitle_view_tests.cpp stubs them; the floating-bar line itself only exists in
// SUBREC_HAS_SUBTITLE builds, so this build (which does not define it) checks the safe
// fallback: no line, 264-wide bar, no QML warnings.

namespace {
// The frozen SubtitleService surface F reads (subtitle/service/subtitle_service.h).
class LiveService : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString state READ state NOTIFY changed)
    Q_PROPERTY(bool available READ available NOTIFY changed)
    Q_PROPERTY(QString currentLine READ line NOTIFY currentLineChanged)
    Q_PROPERTY(QString currentConfirmed READ confirmed NOTIFY currentLineChanged)
    Q_PROPERTY(QString currentTentative READ tentative NOTIFY currentLineChanged)
    Q_PROPERTY(int degradeLevel READ level NOTIFY changed)
    Q_PROPERTY(QString degradeReason READ reason NOTIFY changed)
    Q_PROPERTY(QVariantList wordPacks READ wordPacks NOTIFY wordPacksChanged)
public:
    QVariantList packs;
    QVariantList wordPacks() const { return packs; }
    Q_INVOKABLE void setWordPackEnabled(const QString &id, bool enabled)
    {
        for (auto &item : packs) {
            auto pack = item.toMap();
            if (pack["id"].toString() == id) pack["enabled"] = enabled;
            item = pack;
        }
        emit wordPacksChanged();
    }
    int refreshes = 0;
    Q_INVOKABLE void refreshWordPacks() { ++refreshes; }
    QString stateValue = "live";
    bool availableValue = true;
    QString confirmedText = "已确认的字";
    QString tentativeText = "未确认的字";
    int levelValue = 0;
    QString reasonText;
    QString state() const { return stateValue; }
    bool available() const { return availableValue; }
    QString line() const { return confirmedText + tentativeText; }
    QString confirmed() const { return confirmedText; }
    QString tentative() const { return tentativeText; }
    int level() const { return levelValue; }
    QString reason() const { return reasonText; }
    void push() { emit changed(); }
signals:
    void changed();
    void currentLineChanged();
    void wordPacksChanged();
};

// ModelManager stub whose invokables record the call order (acceptLicense → requestDownload).
class OrderManager : public QObject {
    Q_OBJECT
    Q_PROPERTY(QVariantList models READ models NOTIFY changed)
public:
    QString statusValue = "installed";
    QStringList calls;
    QVariantList models() const
    {
        return {QVariantMap{{"modelId", "sensevoice-small"}, {"status", statusValue},
                            {"inUse", false}, {"licenseVersion", "v1"},
                            {"licenseText", "Test licence text"}}};
    }
    Q_INVOKABLE void acceptLicense(const QString &, const QString &version)
    {
        calls << QStringLiteral("acceptLicense:") + version;
    }
    Q_INVOKABLE void requestDownload(const QString &modelId)
    {
        calls << QStringLiteral("requestDownload");
        Q_UNUSED(modelId)
        statusValue = QStringLiteral("downloading");
        emit changed();
    }
    Q_INVOKABLE void cancelDownload(const QString &modelId)
    {
        calls << "cancelDownload:" + modelId;
    }
    Q_INVOKABLE QString remove(const QString &)
    {
        statusValue = QStringLiteral("notInstalled");
        emit changed();
        return {};
    }
signals:
    void changed();
};

// The recorder facade shape ControlBar reads (as in recorder_view_tests.cpp).
// Stand-in for FFGLItem, which main.cpp registers as GLPreview/GLView.
class FakePreview : public QQuickItem {
    Q_OBJECT
    Q_PROPERTY(bool keepRatio MEMBER keepRatio)
public:
    bool keepRatio = false;
};

class FakeRecorder : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString captureState MEMBER captureState NOTIFY captureStateChanged)
    Q_PROPERTY(QString captureTimeText MEMBER captureTimeText NOTIFY captureTimeTextChanged)
    Q_PROPERTY(QString outputPath MEMBER outputPath NOTIFY outputPathChanged)
    Q_PROPERTY(QString outputFileName MEMBER outputFileName NOTIFY outputFileNameChanged)
    Q_PROPERTY(QVariantList captureDevices MEMBER captureDevices NOTIFY captureDevicesChanged)
public:
    QString captureState = "Running";
    QString captureTimeText = "00:12";
    QString outputPath = "/tmp";
    QString outputFileName = "session.mp4";
    QVariantList captureDevices = {QVariantMap{{"kind", "screen"}, {"available", true},
                                               {"name", "Screen"}}};
signals:
    void captureStateChanged();
    void captureTimeTextChanged();
    void outputPathChanged();
    void outputFileNameChanged();
    void captureDevicesChanged();
};
} // namespace

class SubtitleLiveUiTests : public QObject {
    Q_OBJECT
private slots:
    void forwardsLineAndDegradeProperties()
    {
        QTemporaryDir directory;
        setUiSettingsIniPath(directory.filePath("ui.ini"));
        SubtitleView view(nullptr);
        // Unattached: empty strings / 0, whatever the (not yet existing) service says.
        QCOMPARE(view.currentLine(), QString());
        QCOMPARE(view.currentConfirmed(), QString());
        QCOMPARE(view.currentTentative(), QString());
        QCOMPARE(view.degradeLevel(), 0);
        QCOMPARE(view.degradeReason(), QString());

        LiveService service;
        QSignalSpy lineSpy(&view, &SubtitleView::currentLineChanged);
        QSignalSpy serviceSpy(&view, &SubtitleView::serviceChanged);
        view.attach(&service, {});
        QCOMPARE(view.currentLine(), QStringLiteral("已确认的字未确认的字"));
        QCOMPARE(view.currentConfirmed(), QStringLiteral("已确认的字"));
        QCOMPARE(view.currentTentative(), QStringLiteral("未确认的字"));
        QCOMPARE(view.degradeLevel(), 0);
        QVERIFY(view.degradeReason().isEmpty());

        emit service.currentLineChanged();
        QCOMPARE(lineSpy.count(), 2); // one at attach, one from the signal just emitted
        service.levelValue = 3;
        service.reasonText = QStringLiteral("录完后生成");
        service.push();
        QCOMPARE(view.degradeLevel(), 3);
        QCOMPARE(view.degradeReason(), QStringLiteral("录完后生成"));
        QVERIFY(serviceSpy.count() >= 1);
        service.confirmedText.clear();
        service.tentativeText.clear();
        emit service.currentLineChanged();
        QVERIFY(view.currentLine().isEmpty());

        view.attach(nullptr, {});
        QVERIFY(view.currentLine().isEmpty());
        QCOMPARE(view.degradeLevel(), 0);
        QVERIFY(view.degradeReason().isEmpty());
        setUiSettingsIniPath({});
    }

    void displaySwitchDefaultsAndPersistence()
    {
        QTemporaryDir directory;
        setUiSettingsIniPath(directory.filePath("ui.ini"));
        SubtitleView view(nullptr);
        QVERIFY(view.showControlBarLine());
        QVERIFY(!view.showFloatingLine());
        QSignalSpy settingsSpy(&view, &SubtitleView::settingsChanged);
        view.setShowControlBarLine(false);
        view.setShowFloatingLine(true);
        QVERIFY(!view.showControlBarLine());
        QVERIFY(view.showFloatingLine());
        view.setShowControlBarLine(false); // no-op: value unchanged, no extra NOTIFY
        QCOMPARE(settingsSpy.count(), 2);
        // Still writable while locked: they only toggle what the UI shows (§12.3).
        view.setCapturing(true);
        QVERIFY(view.settingsLocked());
        view.setShowFloatingLine(false);
        QVERIFY(!view.showFloatingLine());
        setUiSettingsIniPath({});
    }

    void badgeDegradeTexts()
    {
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.loadFromModule("SubRec.Ui", QStringLiteral("SubtitleBadge"));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> badge(component.create());
        QVERIFY(badge != nullptr);
        const auto label = [&badge] { return badge->property("__label").toString(); };

        badge->setProperty("uiState", QStringLiteral("live"));
        badge->setProperty("degradeLevel", 0);
        QCOMPARE(label(), QStringLiteral("字幕：识别中"));
        badge->setProperty("mode", QStringLiteral("after"));
        QCOMPARE(label(), QStringLiteral("字幕：录后生成"));

        badge->setProperty("mode", QStringLiteral("live"));
        badge->setProperty("degradeLevel", 3);
        badge->setProperty("degradeReason", QStringLiteral("优先保证录制流畅"));
        QCOMPARE(label(), QStringLiteral("字幕：录完后生成"));

        // §6.3: L3 never rises on its own — live+L3 → lagging is restoreLive() (恢复中)
        // until the level leaves L2 again.
        badge->setProperty("uiState", QStringLiteral("lagging"));
        badge->setProperty("degradeLevel", 2);
        QCOMPARE(label(), QStringLiteral("字幕：恢复中"));
        badge->setProperty("lagSeconds", 42.0);
        QCOMPARE(label(), QStringLiteral("字幕：恢复中"));
        badge->setProperty("degradeLevel", 1);
        badge->setProperty("uiState", QStringLiteral("live"));
        QCOMPARE(label(), QStringLiteral("字幕：识别中"));
        badge->setProperty("uiState", QStringLiteral("lagging"));
        badge->setProperty("degradeLevel", 2);
        QCOMPARE(label(), QStringLiteral("字幕：落后 42 秒"));
        // L3 → L4 keeps the failed wording, not 恢复中.
        badge->setProperty("degradeLevel", 3);
        badge->setProperty("uiState", QStringLiteral("live"));
        badge->setProperty("degradeLevel", 4);
        badge->setProperty("uiState", QStringLiteral("failed"));
        QCOMPARE(label(), QStringLiteral("字幕：失败"));
    }

    void subtitleStripShowsOneLineAtATime()
    {
        QTemporaryDir directory;
        setUiSettingsIniPath(directory.filePath("ui.ini"));
        openUiSettings()->setValue("asr/mode", "live");
        LiveService service;
        service.confirmedText.clear();
        service.tentativeText.clear();
        SubtitleView view(nullptr);
        view.attach(&service, {});
        SubtitleView::setInstance(&view);
        FakeRecorder recorder;
        RecorderView recorderView(nullptr);
        recorderView.attach(&recorder, {});
        RecorderView::setInstance(&recorderView);
        QCOMPARE(recorderView.uiState(), QStringLiteral("running"));

        QQmlEngine engine;
        QSignalSpy warnings(&engine, &QQmlEngine::warnings);
        QQmlComponent component(&engine);
        component.loadFromModule("SubRec.Ui", QStringLiteral("SubtitleStrip"));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> object(component.create());
        QVERIFY(object != nullptr);
        QQuickWindow window;
        window.resize(1000, 800);
        auto *strip = qobject_cast<QQuickItem *>(object.get());
        strip->setParentItem(window.contentItem());
        strip->setWidth(673); // PC3's 1081 px window
        strip->setHeight(strip->implicitHeight());
        auto *text = strip->findChild<QQuickItem *>(QStringLiteral("subtitleStripText"));
        auto *hint = strip->findChild<QQuickItem *>(QStringLiteral("subtitleStripHint"));
        QVERIFY(text && hint);
        const auto say = [&service](const char *confirmed, const char *tentative = "") {
            service.confirmedText = QString::fromUtf8(confirmed);
            service.tentativeText = QString::fromUtf8(tentative);
            emit service.currentLineChanged();
        };
        const auto shown = [text] { return text->property("text").toString(); };
        QCOMPARE(hint->property("text").toString(), QStringLiteral("正在听…"));
        QVERIFY(!text->isVisible());

        // The line grows word by word: confirmed and tentative words together.
        say("赵松元的", "投球");
        QCOMPARE(shown(), QStringLiteral("赵松元的投球"));
        QVERIFY(text->isVisible() && !hint->isVisible());
        QCOMPARE(text->property("lineCount").toInt(), 1);
        // A finished clause stays without its comma until the next one has a word.
        say("赵松元的投球攻门非常精彩，");
        QCOMPARE(shown(), QStringLiteral("赵松元的投球攻门非常精彩"));
        say("赵松元的投球攻门非常精彩，对方");
        QCOMPARE(shown(), QStringLiteral("对方"));
        // The end of one line and the start of the next in one update: first line completes first.
        say("赵松元的投球攻门非常精彩，对方门将也是做出了极限扑救。当然");
        QCOMPARE(shown(), QStringLiteral("对方门将也是做出了极限扑救"));
        QTRY_COMPARE(shown(), QStringLiteral("当然"));

        // An empty final clears the current sentence at once (2026-12-24 PC3 log); the line stays.
        say("");
        QCOMPARE(shown(), QStringLiteral("当然"));
        QVERIFY(text->isVisible());

        const auto lines = [&](const QString &sentence) {
            QVariant result;
            QMetaObject::invokeMethod(strip, "linesOf", Q_RETURN_ARG(QVariant, result), Q_ARG(QString, sentence));
            return result.toStringList();
        };
        // Short clauses stay together; 20 characters is the limit; words and numbers stay whole.
        QCOMPARE(lines(QStringLiteral("当然，赵松元引起关注，可不仅仅是因为头球啊！")),
                 (QStringList{QStringLiteral("当然，赵松元引起关注"), QStringLiteral("可不仅仅是因为头球啊！")}));
        QCOMPARE(lines(QStringLiteral("一二三四五六七八九十一二三四五六七八九十一二")),
                 (QStringList{QStringLiteral("一二三四五六七八九十一二三四五六七八九十"), QStringLiteral("一二")}));
        QCOMPARE(lines(QStringLiteral("你要知道他的身高有1.94米。")), QStringList{QStringLiteral("你要知道他的身高有1.94米")});
        QCOMPARE(lines(QStringLiteral("this is a subtitle line made of whole words only")),
                 (QStringList{QStringLiteral("this is a subtitle line made of whole"), QStringLiteral("words only")}));
        for (const QString &whole : {QStringLiteral("国足没有放弃，这次万向前场得球之后，精彩转身抡出一脚世界波。")})
            for (int n = 1; n < whole.size(); ++n) { // a complete line never changes while the sentence grows
                const auto now = lines(whole.left(n)), later = lines(whole.left(n + 1));
                for (int i = 0; i + 1 < now.size(); ++i) QCOMPARE(later[i], now[i]);
            }

        service.levelValue = 2; // §6.2: no live text from L2 on
        service.reasonText = QStringLiteral("字幕正在追赶");
        service.push();
        QTRY_VERIFY(hint->isVisible());
        QVERIFY(!text->isVisible());
        QCOMPARE(hint->property("text").toString(), service.reasonText);
        service.levelValue = 0;
        service.push();
        say("继续");
        QCOMPARE(shown(), QStringLiteral("继续"));

        const qreal bandHeight = strip->implicitHeight();
        QVERIFY(bandHeight <= 48);
        recorder.captureState = QStringLiteral("Paused");
        emit recorder.captureStateChanged();
        QTRY_VERIFY(!text->isVisible());
        QCOMPARE(hint->property("text").toString(), QStringLiteral("已暂停"));
        QCOMPARE(strip->implicitHeight(), bandHeight);

        QVERIFY(strip->property("wanted").toBool());
        view.setShowControlBarLine(false);
        QVERIFY(!strip->property("wanted").toBool());
        QCOMPARE(warnings.count(), 0);
        RecorderView::setInstance(nullptr);
        SubtitleView::setInstance(nullptr);
        setUiSettingsIniPath({});
    }

    void recordPageKeepsStripAndButtonsOnScreen()
    {
        qmlRegisterType<FakePreview>("GLPreview", 1, 0, "GLView");
        QTemporaryDir directory;
        setUiSettingsIniPath(directory.filePath("ui.ini"));
        openUiSettings()->setValue("asr/mode", "live");
        LiveService service;
        SubtitleView view(nullptr);
        view.attach(&service, {});
        SubtitleView::setInstance(&view);
        FakeRecorder recorder;
        RecorderView recorderView(nullptr);
        recorderView.attach(&recorder, {});
        RecorderView::setInstance(&recorderView);

        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.loadFromModule("SubRec.Ui", QStringLiteral("RecordPage"));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> object(component.create());
        QVERIFY(object != nullptr);
        QQuickWindow window;
        auto *page = qobject_cast<QQuickItem *>(object.get());
        page->setParentItem(window.contentItem());
        window.show(); // the page's Columns lay out on polish, which needs a shown window
        auto *strip = page->findChild<QQuickItem *>(QStringLiteral("subtitleStrip"));
        auto *bar = page->findChild<QQuickItem *>(QStringLiteral("controlBar"));
        auto *sources = page->findChild<QQuickItem *>(QStringLiteral("sourcePanel"));
        QVERIFY(strip && bar && sources);
        const auto rect = [page](QQuickItem *item) {
            return item->mapRectToItem(page, QRectF(0, 0, item->width(), item->height()));
        };
        // Page sizes at 1280x800, the 1081x705 window used on PC3, and the 960x640 minimum
        // (title bar 40, nav rail 200 / 64 / 64).
        for (const QSizeF size : {QSizeF(1080, 760), QSizeF(1017, 665), QSizeF(896, 600)}) {
            window.resize(size.toSize());
            page->setSize(size);
            QTRY_COMPARE(strip->width(), page->property("previewWidth").toReal());
            const qreal previewHeight = page->property("previewHeight").toReal();
            QVERIFY(previewHeight >= 180);
            QTRY_COMPARE(rect(strip).top(), 40 + 16 + previewHeight + 8);
            QTRY_COMPARE(rect(bar).top(), rect(strip).bottom() + 16);
            QVERIFY2(rect(bar).bottom() <= size.height(), "record buttons on screen without scrolling");
            QVERIFY(rect(sources).bottom() >= rect(bar).bottom() - 0.5);
        }
        // Switched off: the preview takes the room back.
        const qreal before = page->property("previewHeight").toReal();
        view.setShowControlBarLine(false);
        QTRY_VERIFY(!strip->isVisible());
        QVERIFY(page->property("previewHeight").toReal() > before);
        QTRY_VERIFY(qAbs(rect(bar).top() - (40 + 16 + page->property("previewHeight").toReal() + 16)) < 0.5);
        object.reset();
        RecorderView::setInstance(nullptr);
        SubtitleView::setInstance(nullptr);
        setUiSettingsIniPath({});
    }

    void floatingBarLineFallsBackWhenUndefined()
    {
        // This build does not define SUBREC_HAS_SUBTITLE, so FloatingBarView has no
        // subtitleLine property: FloatingBar.qml's dynamic read must yield "" — bar stays
        // 264 wide, the line text hidden and zero-width, no QML warnings.
        FloatingBarView barView(nullptr);
        FloatingBarView::setInstance(&barView);
        QQmlEngine engine;
        QSignalSpy warnings(&engine, &QQmlEngine::warnings);
        QQmlComponent component(&engine);
        component.loadFromModule("SubRec.Ui", QStringLiteral("FloatingBar"));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> object(component.create());
        QVERIFY(object != nullptr);
        auto *window = qobject_cast<QQuickWindow *>(object.get());
        QVERIFY(window != nullptr);
        QCOMPARE(window->width(), 264.0);
        // Items declared inside a Window are QObject children of the window itself
        // (contentItem() is only their visual parent); look under contentItem() as well.
        const auto lineName = QStringLiteral("subtitleLineText");
        auto *line = window->findChild<QQuickItem *>(lineName);
        if (!line)
            line = window->contentItem()->findChild<QQuickItem *>(lineName);
        QVERIFY(line != nullptr);
        QVERIFY(!line->isVisible());
        QCOMPARE(line->width(), 0.0);
        QCOMPARE(window->property("subtitleLine").toString(), QString());
        QCOMPARE(warnings.count(), 0);
        FloatingBarView::setInstance(nullptr);
    }

    // Drafts come from the final model: the page offers no second model and no draft switch.
    void settingsOfferNoSeparateDraftModel()
    {
        QTemporaryDir directory;
        setUiSettingsIniPath(directory.filePath("ui.ini"));
        LiveService service;
        service.stateValue = "idle";
        SubtitleView view(nullptr);
        view.attach(&service, {});
        QQmlEngine engine;
        auto *catalog = new ModelCatalog(&engine);
        OrderManager manager;
        catalog->attach(&manager);
        ModelCatalog::setInstance(catalog);
        view.setModelCatalog(catalog);
        SubtitleView::setInstance(&view);
        QSignalSpy warnings(&engine, &QQmlEngine::warnings);
        QQmlComponent component(&engine);
        component.setData("import QtQuick\nimport SubRec.Ui\nWindow { width: 768; height: 1200; visible: true\n"
                          "SubtitleSettings { width: parent.width } }",
                          QUrl("qrc:/subtitle_live_ui_tests/Settings.qml"));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> window(component.create());
        QVERIFY(window != nullptr);
        int rows = 0;
        QList<QQuickItem *> items{qobject_cast<QQuickWindow *>(window.get())->contentItem()};
        for (int i = 0; i < items.size(); ++i) { // visual tree: the model rows are Repeater delegates
            auto *item = items[i];
            items += item->childItems();
            const auto text = item->property("text").toString() + item->property("title").toString();
            QVERIFY2(!text.contains("Paraformer") && !text.contains(QStringLiteral("草稿")), qPrintable(text));
            rows += item->objectName() == "modelStatus";
        }
        QCOMPARE(rows, catalog->models()->count());
        QCOMPARE(warnings.count(), 0);
        window.reset();
        SubtitleView::setInstance(nullptr);
        ModelCatalog::setInstance(nullptr);
        setUiSettingsIniPath({});
    }

    // Typed words are stored without leaving the field, and while recording nothing changes.
    void settingsStoreTheWordList()
    {
        QTemporaryDir directory;
        setUiSettingsIniPath(directory.filePath("ui.ini"));
        openUiSettings()->setValue("asr/glossary", QStringLiteral("传中"));
        LiveService service;
        service.stateValue = "idle";
        SubtitleView view(nullptr);
        view.attach(&service, {});
        QQmlEngine engine;
        SubtitleView::setInstance(&view);
        QSignalSpy warnings(&engine, &QQmlEngine::warnings);
        QQmlComponent component(&engine);
        component.setData("import QtQuick\nimport SubRec.Ui\nWindow { width: 768; height: 1300; visible: true\n"
                          "SubtitleSettings { width: parent.width } }",
                          QUrl("qrc:/subtitle_live_ui_tests/WordList.qml"));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> window(component.create());
        QVERIFY(window != nullptr);
        auto *field = window->findChild<QQuickItem *>("glossaryField");
        auto *input = window->findChild<QQuickItem *>("textAreaInput");
        QVERIFY(field && input);
        QCOMPARE(input->property("text").toString(), QStringLiteral("传中"));
        QTRY_COMPARE(field->height(), 132.0); // laid out with the next frame
        QTRY_COMPARE(field->width(), 464.0);
        input->forceActiveFocus();
        QMetaObject::invokeMethod(input, "append", Q_ARG(QString, QStringLiteral("优7=U17")));
        QTRY_COMPARE(view.glossary(), QStringLiteral("传中\n优7=U17"));
        QCOMPARE(input->property("text").toString(), QStringLiteral("传中\n优7=U17"));
        view.setCapturing(true);
        QTRY_VERIFY(input->property("readOnly").toBool());
        QCOMPARE(warnings.count(), 0);
        window.reset();
        SubtitleView::setInstance(nullptr);
        setUiSettingsIniPath({});
    }

    // Word packs come from the service; their switches also work while recording.
    void settingsListTheWordPacks()
    {
        QTemporaryDir directory;
        setUiSettingsIniPath(directory.filePath("ui.ini"));
        const auto pack = [](const char *id, const char *name, int words, bool builtIn, const char *error) {
            return QVariantMap{{"id", id}, {"name", name}, {"note", builtIn ? "说明文字" : ""}, {"words", words},
                               {"builtIn", builtIn}, {"enabled", false}, {"error", error}};
        };
        LiveService service;
        service.packs = {pack("football", "足球解说", 49, true, ""), pack("mine", "我的球员", 2, false, ""),
                         pack("broken", "旧编码", 0, false, "不是 UTF-8 编码")};
        SubtitleView view(nullptr);
        view.attach(&service, {});
        QQmlEngine engine;
        SubtitleView::setInstance(&view);
        QSignalSpy warnings(&engine, &QQmlEngine::warnings);
        QQmlComponent component(&engine);
        component.setData("import QtQuick\nimport SubRec.Ui\nWindow { width: 768; height: 1500; visible: true\n"
                          "SubtitleSettings { width: parent.width } }",
                          QUrl("qrc:/subtitle_live_ui_tests/WordPacks.qml"));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> window(component.create());
        QVERIFY(window != nullptr);
        QCOMPARE(service.refreshes, 1);
        const auto find = [&](const QString &name) -> QQuickItem * {
            QList<QQuickItem *> items{qobject_cast<QQuickWindow *>(window.get())->contentItem()};
            for (int i = 0; i < items.size(); ++i) {
                if (items[i]->objectName() == name) return items[i];
                items += items[i]->childItems();
            }
            return nullptr;
        };
        const auto toggle = [&](const QString &name) -> QQuickItem * {
            auto *row = find(name);
            return row ? row->childItems().value(0) : nullptr;
        };
        QVERIFY(toggle("wordPack_football") && toggle("wordPack_mine") && toggle("wordPack_broken"));
        QVERIFY(!toggle("wordPack_broken")->isEnabled());
        auto *folderButton = find("openWordPackFolder");
        QVERIFY(folderButton);
        QTRY_VERIFY(find("wordPack_broken")->height() >= 20); // laid out: rows do not overlap the button
        QTRY_VERIFY(folderButton->y() >= find("wordPack_broken")->y() + find("wordPack_broken")->height());
        view.setCapturing(true);
        QVERIFY(toggle("wordPack_mine")->isEnabled());
        const auto centre = toggle("wordPack_mine")->mapToScene(QPointF(18, 10)).toPoint();
        QTest::mouseClick(qobject_cast<QQuickWindow *>(window.get()), Qt::LeftButton, {}, centre);
        QTRY_VERIFY(view.wordPacks().at(1).toMap()["enabled"].toBool());
        QTRY_VERIFY(toggle("wordPack_mine")->property("checked").toBool());
        QVERIFY(!toggle("wordPack_football")->property("checked").toBool());
        QCOMPARE(warnings.count(), 0);
        window.reset();
        SubtitleView::setInstance(nullptr);
        setUiSettingsIniPath({});
    }

    void licenseOrderAndInUseLock()
    {
        QTemporaryDir directory;
        setUiSettingsIniPath(directory.filePath("ui.ini"));
        ModelCatalog catalog(nullptr);
        OrderManager manager;
        catalog.attach(&manager);
        catalog.acceptLicenseAndDownload(QStringLiteral("sensevoice-small"));
        // §10.3 E reflection contract: acceptance is recorded before the download starts.
        const QStringList expectedCalls{QStringLiteral("acceptLicense:v1"),
                                        QStringLiteral("requestDownload")};
        QCOMPARE(manager.calls, expectedCalls);

        LiveService service;
        service.stateValue = QStringLiteral("idle");
        SubtitleView view(nullptr);
        view.attach(&service, {});
        view.setModelCatalog(&catalog); // ignored once settings are locked
        manager.statusValue = QStringLiteral("installed");
        emit manager.changed();
        QVERIFY(catalog.selectedModelReady());
        QVERIFY(!view.settingsLocked());
        QVERIFY(!catalog.modelInfo(QStringLiteral("sensevoice-small"))
                     .value(QStringLiteral("inUse")).toBool());

        view.setCapturing(true); // recording: the selected model is in use, delete grayed
        QVERIFY(view.settingsLocked());
        QVERIFY(catalog.modelInfo(QStringLiteral("sensevoice-small"))
                    .value(QStringLiteral("inUse")).toBool());
        QVERIFY(!catalog.remove(QStringLiteral("sensevoice-small")).isEmpty());

        view.setCapturing(false);
        QVERIFY(!view.settingsLocked());
        QVERIFY(!catalog.modelInfo(QStringLiteral("sensevoice-small"))
                     .value(QStringLiteral("inUse")).toBool());
        QVERIFY(catalog.remove(QStringLiteral("sensevoice-small")).isEmpty());
        setUiSettingsIniPath({});
    }
};

QTEST_MAIN(SubtitleLiveUiTests)
#include "subtitle_live_ui_tests.moc"
