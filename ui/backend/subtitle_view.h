#ifndef SUBREC_UI_SUBTITLE_VIEW_H
#define SUBREC_UI_SUBTITLE_VIEW_H

#include <QObject>
#include <QPointer>
#include <QString>
#include <QVariantList>
#include <QtQml/qqmlregistration.h>
#include <functional>

QT_BEGIN_NAMESPACE
class QQmlEngine;
class QJSEngine;
QT_END_NAMESPACE

namespace subrec::ui {

class ModelCatalog;

// Module U8. GUI thread. QML singleton `SubtitleView`: everything P1 (D panel subtitle
// section, control-bar SubtitleBadge), P2 (subtitle column) and P3-4 read about AI subtitles.
//
// The subtitle service does not exist in this branch yet. When it lands, main.cpp attaches
// the SubtitleService QObject (QML context name "subtitle", AI_SUBTITLE_DESIGN §5.7); property
// names forwarded below are the FROZEN ones from m0_headers/subtitle/service/
// subtitle_service_api.h (available/state/progress/lagSeconds/lastSrtPath/lastError,
// openLastSrtFolder). Unattached: state "off", available false — the UI shows U1 and
// recording is never blocked (§1.3 rule 5).
class SubtitleView : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

    // A SubtitleService is attached (main.cpp). False in this branch until the AI-subtitle
    // work lands: P1 hides its subtitle section and the control-bar badge, P3 hides the
    // "AI 字幕" sub-page (UI_BATCH_PLAN.md §6 decision 9). Not the frozen `available`.
    Q_PROPERTY(bool serviceAttached READ serviceAttached NOTIFY serviceChanged)

    // ---- forwarded (frozen names) ----
    Q_PROPERTY(bool available READ available NOTIFY serviceChanged)
    // "off" | "unavailable" | "idle" | "live" | "lagging" | "finishing" | "done" | "failed".
    Q_PROPERTY(QString state READ state NOTIFY serviceChanged)
    Q_PROPERTY(qreal progress READ progress NOTIFY serviceChanged)     // 0..1 (finishing)
    Q_PROPERTY(qreal lagSeconds READ lagSeconds NOTIFY serviceChanged)
    Q_PROPERTY(QString lastSrtPath READ lastSrtPath NOTIFY serviceChanged)
    Q_PROPERTY(QString lastError READ lastError NOTIFY serviceChanged) // Chinese, user-facing
    // design-live-v2.md §10.3 D v2 additions. currentConfirmed/currentTentative are the
    // solid/light halves of the current sentence (§12.2); the service already throttles
    // them to 4 Hz (§9.3), no extra throttling here. degradeLevel 0..4 (§6.2), reason is
    // Chinese. Empty / 0 while no service is attached.
    Q_PROPERTY(QString currentLine READ currentLine NOTIFY currentLineChanged)
    Q_PROPERTY(QString currentConfirmed READ currentConfirmed NOTIFY currentLineChanged)
    Q_PROPERTY(QString currentTentative READ currentTentative NOTIFY currentLineChanged)
    Q_PROPERTY(int degradeLevel READ degradeLevel NOTIFY serviceChanged)
    Q_PROPERTY(QString degradeReason READ degradeReason NOTIFY serviceChanged)

    // ---- asr/* settings (P3-4 table; defaults from AI_SUBTITLE_DESIGN §5.8) ----
    // "off" (first run) | "live" | "after". Locked while capturing or finishing.
    Q_PROPERTY(QString mode READ mode WRITE setMode NOTIFY settingsChanged)
    // mode != "off". Setting true restores the last non-off mode (default "live").
    Q_PROPERTY(bool enabled READ enabled WRITE setEnabled NOTIFY settingsChanged)
    Q_PROPERTY(QString modelId READ modelId WRITE setModelId NOTIFY settingsChanged)   // default SenseVoice Small id
    Q_PROPERTY(int maxCharsPerLine READ maxCharsPerLine WRITE setMaxCharsPerLine NOTIFY settingsChanged) // 14|16|18|20|24, 18
    Q_PROPERTY(int threads READ threads WRITE setThreads NOTIFY settingsChanged)       // 1..4, 2 (1 below 8 logical CPUs)
    Q_PROPERTY(int defaultThreads READ defaultThreads CONSTANT)
    // 常用词纠正: one entry per line, format in subtitle/core/glossary.h (parseGlossary).
    Q_PROPERTY(QString glossary READ glossary WRITE setGlossary NOTIFY settingsChanged)
    // 词库: the word packs the service found, {id, name, note, words, builtIn, enabled, error}.
    // Not locked while recording: a change applies from the next words on.
    Q_PROPERTY(QVariantList wordPacks READ wordPacks NOTIFY wordPacksChanged)
    Q_PROPERTY(bool srtBom READ srtBom WRITE setSrtBom NOTIFY settingsChanged)         // true
    Q_PROPERTY(bool keepSpool READ keepSpool WRITE setKeepSpool NOTIFY settingsChanged) // false
    // Live-display switches (design-live-v2.md §12.3 "录制中显示"). Not locked while
    // recording: they only toggle what the UI shows, and the running capture picks the
    // change up on the next line update.
    Q_PROPERTY(bool showControlBarLine READ showControlBarLine WRITE setShowControlBarLine NOTIFY settingsChanged) // true
    Q_PROPERTY(bool showFloatingLine READ showFloatingLine WRITE setShowFloatingLine NOTIFY settingsChanged)      // false
    Q_PROPERTY(QString modelDir READ modelDir NOTIFY settingsChanged)                  // read-only path

    // ---- derived ----
    // UI state code for §3.2.4 U1–U10: "off" | "needModel" | "downloading" | "unavailable" |
    // "ready" | "live" | "lagging" | "finishing" | "done" | "failed". Combines `state`,
    // ModelCatalog download status and `mode` (live vs after only changes texts).
    Q_PROPERTY(QString uiState READ uiState NOTIFY uiStateChanged)
    // True in live/lagging/finishing (and while capturing): settings marked 🔒 are locked.
    Q_PROPERTY(bool settingsLocked READ settingsLocked NOTIFY uiStateChanged)
    // R6: video the current/last job belongs to; "" if the service cannot tell.
    Q_PROPERTY(QString currentJobVideoPath READ currentJobVideoPath NOTIFY serviceChanged)

public:
    explicit SubtitleView(QObject *parent); // no default: see singleton_provider.h
    ~SubtitleView() override;

    static void setInstance(SubtitleView *instance);
    static SubtitleView *create(QQmlEngine *engine, QJSEngine *);

    // service: SubtitleService QObject (borrowed). reloadSettings: ISubtitleService::
    // reloadSettings(), called after any asr/* write. Either may be null/empty.
    void attach(QObject *service, std::function<void()> reloadSettings);

    // Optional model/capture inputs for INT-A; no subtitle service is required at startup.
    void setModelCatalog(ModelCatalog *catalog);
    void setCapturing(bool capturing);

    bool serviceAttached() const;
    bool available() const;
    QString state() const;
    qreal progress() const;
    qreal lagSeconds() const;
    QString lastSrtPath() const;
    QString lastError() const;
    QString currentLine() const;
    QString currentConfirmed() const;
    QString currentTentative() const;
    int degradeLevel() const;
    QString degradeReason() const;
    QString mode() const;
    void setMode(const QString &mode);
    bool enabled() const;
    void setEnabled(bool enabled);
    QString modelId() const;
    void setModelId(const QString &id);
    int maxCharsPerLine() const;
    void setMaxCharsPerLine(int chars);
    int threads() const;
    void setThreads(int threads);
    int defaultThreads() const;
    QString glossary() const;
    void setGlossary(const QString &text);
    QVariantList wordPacks() const;
    bool srtBom() const;
    void setSrtBom(bool bom);
    bool keepSpool() const;
    void setKeepSpool(bool keep);
    bool showControlBarLine() const;
    void setShowControlBarLine(bool show);
    bool showFloatingLine() const;
    void setShowFloatingLine(bool show);
    QString modelDir() const;
    QString uiState() const;
    bool settingsLocked() const;
    QString currentJobVideoPath() const;

    Q_INVOKABLE void openLastSrtFolder(); // forwarded (U9 action, T2)
    Q_INVOKABLE void openModelDir();      // P3-4 "打开"
    Q_INVOKABLE void setWordPackEnabled(const QString &id, bool enabled);
    Q_INVOKABLE void refreshWordPacks();
    Q_INVOKABLE void openWordPackFolder(); // creates it on first use

signals:
    void serviceChanged();
    void currentLineChanged();
    void settingsChanged();
    void wordPacksChanged();
    void uiStateChanged();
    // §3.2.4 rule 1: enabling with the selected model not installed -> AppWindow opens D2.
    void modelDownloadPromptRequested(const QString &modelId);
    // Edge-triggered from state changes: T2/T3 toasts, N3 when hidden.
    void subtitleDone(const QString &srtPath);
    void subtitleFailed(const QString &error);

private slots:
    void onServiceChanged();
    void onCurrentLineChanged();
    // settingsLocked() rides uiStateChanged: keep the catalog's "selected model in use"
    // (delete disabled) in step with recording / finishing.
    void pushSelectionLock();
private:
    QPointer<QObject> service_;
    QPointer<ModelCatalog> catalog_;
    bool capturing_ = false;
    QString previousState_;
    std::function<void()> reloadSettings_;
};

} // namespace subrec::ui

#endif // SUBREC_UI_SUBTITLE_VIEW_H
