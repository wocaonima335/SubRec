#pragma once

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcessEnvironment>
#include <QSaveFile>
#include <QStringList>
#include <algorithm>
#include <cstdint>
#include <optional>
#include <vector>

namespace capture::test {

struct StreamDiagOptions {
    QString jsonlPath;
    QString clip = QStringLiteral("autotest");
    QString category = QStringLiteral("zh");
};

inline StreamDiagOptions streamDiagOptions(
    const QProcessEnvironment &env = QProcessEnvironment::systemEnvironment())
{
    StreamDiagOptions options;
    options.jsonlPath = env.value(QStringLiteral("SUBREC_AUTOTEST_STREAM_JSONL"));
    const auto clip = env.value(QStringLiteral("SUBREC_AUTOTEST_CLIP")).trimmed();
    if (!clip.isEmpty()) options.clip = clip;
    const auto category = env.value(QStringLiteral("SUBREC_AUTOTEST_CATEGORY"));
    if (category == QLatin1String("zh") || category == QLatin1String("mix")
        || category == QLatin1String("en")) options.category = category;
    return options;
}

struct StreamDiagMetrics {
    uint64_t streamN = 0;
    double streamLagMaxSec = 0;
    uint64_t streamRevisions = 0;
    QString streamFallbackReason;
    uint64_t streamKills = 0;
};

// 使用 JSON 字符串转义，确保空串、换行、引号和中文均能在单行日志中无损往返。
inline QByteArray streamJsonString(const QString &value)
{
    const auto array = QJsonDocument(QJsonArray{value}).toJson(QJsonDocument::Compact);
    return array.mid(1, array.size() - 2);
}

inline QByteArray streamDiagLog(const StreamDiagMetrics &d)
{
    return "[SubDiag:stream] streamN=" + QByteArray::number(qulonglong(d.streamN))
        + " streamLagMax=" + QByteArray::number(d.streamLagMaxSec, 'g', 17)
        + " streamRevisions=" + QByteArray::number(qulonglong(d.streamRevisions))
        + " streamFallbackReason=" + streamJsonString(d.streamFallbackReason)
        + " streamKills=" + QByteArray::number(qulonglong(d.streamKills));
}

struct StreamDisplayUtt {
    int utt = 0;
    qint64 beginMs = 0, endMs = 0;
    QString disp;
};

class StreamDisplayRecorder {
public:
    // 相同文本或前缀扩展视为延续；替换、缩短、清空结束旧句。
    // 清空本身不生成句；新非空文本开启下一句。时间为显示观察区间 [begin,end)。
    void observe(const QString &line, qint64 nowMs)
    {
        if (m_finished) return;
        nowMs = monotonic(nowMs);
        if (m_active && !line.isEmpty() && line.startsWith(m_rows.back().disp)) {
            m_rows.back().disp = line;
            return;
        }
        close(nowMs);
        if (!line.isEmpty()) {
            m_rows.push_back({static_cast<int>(m_rows.size()) + 1, nowMs, nowMs, line});
            m_active = true;
        }
    }

    void finish(qint64 nowMs)
    {
        if (m_finished) return;
        close(monotonic(nowMs));
        m_finished = true;
    }

    const std::vector<StreamDisplayUtt> &rows() const { return m_rows; }

private:
    qint64 monotonic(qint64 value) { m_lastMs = (std::max)(m_lastMs, value); return m_lastMs; }
    void close(qint64 nowMs)
    {
        if (m_active) m_rows.back().endMs = nowMs;
        m_active = false;
    }
    std::vector<StreamDisplayUtt> m_rows;
    qint64 m_lastMs = 0;
    bool m_active = false, m_finished = false;
};

struct StreamFinalCue {
    qint64 beginMs = 0, endMs = 0;
    QString text;
};

// SRT 与显示记录均以本次录制为零点，不补偿推理延迟；按起始时间拼接所有严格重叠的 cue。
// 零长度区间、仅边界相接、缺少最终 SRT 均不伪造参照。
inline std::optional<QString> streamMatchFinal(const StreamDisplayUtt &utt,
                                              std::vector<StreamFinalCue> cues)
{
    if (utt.endMs <= utt.beginMs) return std::nullopt;
    std::stable_sort(cues.begin(), cues.end(), [](const auto &a, const auto &b) {
        return a.beginMs < b.beginMs;
    });
    QStringList texts;
    for (const auto &cue : cues) {
        if (cue.endMs > cue.beginMs && cue.beginMs < utt.endMs && cue.endMs > utt.beginMs
            && !cue.text.isEmpty()) texts.push_back(cue.text);
    }
    if (texts.isEmpty()) return std::nullopt;
    return texts.join(QLatin1Char(' '));
}

inline QJsonObject streamUttObject(const StreamDisplayUtt &utt, const StreamDiagOptions &options,
                                   const std::optional<QString> &finalText)
{
    return {{QStringLiteral("clip"), options.clip}, {QStringLiteral("category"), options.category},
            {QStringLiteral("utt"), utt.utt}, {QStringLiteral("begin_ms"), utt.beginMs},
            {QStringLiteral("end_ms"), utt.endMs}, {QStringLiteral("disp"), utt.disp},
            {QStringLiteral("final"), finalText ? QJsonValue(*finalText) : QJsonValue(QJsonValue::Null)}};
}

inline QByteArray streamUttJsonl(const QJsonObject &row)
{
    return QJsonDocument(row).toJson(QJsonDocument::Compact) + '\n';
}

inline QByteArray streamUttLog(QJsonObject row)
{
    if (row.value(QStringLiteral("final")).isNull())
        row.insert(QStringLiteral("final_note"), QStringLiteral("no_overlapping_final_srt_cue"));
    return "[SubDiag:streamUtt] " + QJsonDocument(row).toJson(QJsonDocument::Compact);
}

// 未设置路径时不触碰文件；写入失败只返回诊断，不参与 AutoTest 判定。
inline QString writeStreamJsonl(const QString &path, const std::vector<QJsonObject> &rows)
{
    if (path.isEmpty()) return {};
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) return file.errorString();
    for (const auto &row : rows) {
        const auto bytes = streamUttJsonl(row);
        if (file.write(bytes) != bytes.size()) return file.errorString();
    }
    if (!file.commit()) return file.errorString();
    return {};
}

} // namespace capture::test
