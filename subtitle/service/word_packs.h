#pragma once
// 词库（「常用词纠正」的插件）：一个 .txt 就是一个词库，只有文字，不含也不执行代码。
// - 自带的在资源 :/subtitle/wordlists，用户的在 folder()；同名文件以用户的为准。
// - 格式同 parseGlossary。开头的注释行可写「# 名称：…」「# 说明：…」，没有名称时用文件名。
// - id = 不带扩展名的文件名。启用哪些由设置 asr/wordPacks（id 列表）决定，默认全关。
// - 文件夹里的文件增删改约 0.3 s 后自动重读；内容或列表有变化时发 changed()。
// 线程：创建它的线程（SubtitleService 所在的界面线程）。

#include "subtitle/core/glossary.h"

#include <QFileSystemWatcher>
#include <QObject>
#include <QStringList>
#include <QTimer>
#include <QVariantList>

#include <vector>

namespace subtitle {

class WordPacks : public QObject {
    Q_OBJECT
public:
    static constexpr qint64 maxFileBytes = 256 * 1024;

    explicit WordPacks(QString folder, QObject *parent = nullptr);

    QString folder() const { return m_folder; }
    bool createFolder();                          // 不存在时才创建
    void setEnabled(const QStringList &ids);
    void reload();                                // 立即重读；有变化才发 changed()
    // {id, name, note, words, builtIn, enabled, error}：自带的在前，其余按名称排序
    QVariantList list() const;
    std::vector<GlossaryEntry> entries() const;   // 已启用词库的全部词条

signals:
    void changed();

private:
    struct Pack {
        QString id, name, note, error;
        bool builtIn = false;
        std::vector<GlossaryEntry> entries;
        QByteArray bytes;
    };
    static Pack read(const QString &path, bool builtIn);
    void watch();
    bool enabled(const Pack &pack) const { return m_enabled.contains(pack.id, Qt::CaseInsensitive); }

    QString m_folder;
    QStringList m_enabled;
    std::vector<Pack> m_packs;
    QFileSystemWatcher m_watcher;
    QTimer m_settle;
};

} // namespace subtitle
