#include "subtitle/service/word_packs.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStringDecoder>

#include <algorithm>
#include <utility>

static void initWordPackResources() { Q_INIT_RESOURCE(word_packs); }

namespace subtitle {

WordPacks::WordPacks(QString folder, QObject *parent) : QObject(parent), m_folder(std::move(folder))
{
    initWordPackResources();
    // Editors save in several steps, and copying a file reports it before it is complete.
    m_settle.setSingleShot(true);
    m_settle.setInterval(300);
    connect(&m_settle, &QTimer::timeout, this, &WordPacks::reload);
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, [this] { m_settle.start(); });
    connect(&m_watcher, &QFileSystemWatcher::fileChanged, this, [this] { m_settle.start(); });
    reload();
}

bool WordPacks::createFolder()
{
    if (!QDir().mkpath(m_folder)) return false;
    reload();
    return true;
}

void WordPacks::setEnabled(const QStringList &ids)
{
    if (ids == m_enabled) return;
    m_enabled = ids;
    emit changed();
}

WordPacks::Pack WordPacks::read(const QString &path, bool builtIn)
{
    Pack pack;
    pack.id = pack.name = QFileInfo(path).completeBaseName();
    pack.builtIn = builtIn;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        pack.error = QStringLiteral("打不开这个文件");
        return pack;
    }
    if (file.size() > maxFileBytes) {
        pack.error = QStringLiteral("文件太大，最多 %1 KB").arg(maxFileBytes / 1024);
        return pack;
    }
    pack.bytes = file.readAll();
    QStringDecoder decoder(QStringDecoder::Utf8);
    const QString text = decoder(pack.bytes);
    if (decoder.hasError()) {
        pack.error = QStringLiteral("不是 UTF-8 编码，请用记事本另存为 UTF-8");
        return pack;
    }
    for (const auto &line : text.split('\n')) {
        const auto comment = line.trimmed();
        if (!comment.startsWith('#')) break;
        const auto body = comment.mid(1).trimmed();
        for (const auto &[key, value] : {std::pair{QStringLiteral("名称"), &pack.name}, {QStringLiteral("说明"), &pack.note}}) {
            if (!body.startsWith(key)) continue;
            const auto rest = body.mid(key.size()).trimmed();
            if ((rest.startsWith(QChar(0xff1a)) || rest.startsWith(':')) && !rest.mid(1).trimmed().isEmpty())
                *value = rest.mid(1).trimmed().left(40);
        }
    }
    pack.entries = parseGlossary(text.toStdString());
    if (pack.entries.empty()) pack.error = QStringLiteral("里面没有可用的词");
    return pack;
}

void WordPacks::reload()
{
    std::vector<Pack> packs;
    const auto scan = [&](const QString &folder, bool builtIn) {
        for (const auto &file : QDir(folder).entryInfoList({QStringLiteral("*.txt")}, QDir::Files, QDir::Name)) {
            auto pack = read(file.filePath(), builtIn);
            const auto same = std::find_if(packs.begin(), packs.end(), [&](const Pack &p) { return !p.id.compare(pack.id, Qt::CaseInsensitive); });
            if (same == packs.end()) packs.push_back(std::move(pack));
            else *same = std::move(pack);
        }
    };
    scan(QStringLiteral(":/subtitle/wordlists"), true);
    if (QFileInfo(m_folder).isDir()) scan(m_folder, false);
    std::stable_sort(packs.begin(), packs.end(), [](const Pack &a, const Pack &b) {
        return a.builtIn != b.builtIn ? a.builtIn : a.name.localeAwareCompare(b.name) < 0;
    });
    const bool same = std::equal(packs.begin(), packs.end(), m_packs.begin(), m_packs.end(), [](const Pack &a, const Pack &b) {
        return a.id == b.id && a.builtIn == b.builtIn && a.error == b.error && a.bytes == b.bytes;
    });
    m_packs = std::move(packs);
    watch();
    if (!same) emit changed();
}

void WordPacks::watch()
{
    // A file that was replaced is no longer watched, so the list is brought up to date every time.
    QStringList wanted;
    if (QFileInfo(m_folder).isDir()) {
        wanted << m_folder;
        for (const auto &file : QDir(m_folder).entryInfoList({QStringLiteral("*.txt")}, QDir::Files)) wanted << file.filePath();
    }
    const auto watched = m_watcher.directories() + m_watcher.files();
    QStringList add, drop;
    for (const auto &path : wanted) if (!watched.contains(path)) add << path;
    for (const auto &path : watched) if (!wanted.contains(path)) drop << path;
    if (!drop.isEmpty()) m_watcher.removePaths(drop);
    if (!add.isEmpty()) m_watcher.addPaths(add);
}

QVariantList WordPacks::list() const
{
    QVariantList result;
    for (const auto &pack : m_packs)
        result << QVariantMap{{QStringLiteral("id"), pack.id}, {QStringLiteral("name"), pack.name},
                              {QStringLiteral("note"), pack.note}, {QStringLiteral("words"), int(pack.entries.size())},
                              {QStringLiteral("builtIn"), pack.builtIn}, {QStringLiteral("enabled"), enabled(pack)},
                              {QStringLiteral("error"), pack.error}};
    return result;
}

std::vector<GlossaryEntry> WordPacks::entries() const
{
    std::vector<GlossaryEntry> result;
    for (const auto &pack : m_packs)
        if (enabled(pack)) result.insert(result.end(), pack.entries.begin(), pack.entries.end());
    return result;
}

} // namespace subtitle
