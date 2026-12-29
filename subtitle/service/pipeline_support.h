#pragma once
// SubtitleService 与各条管线共用的小工具，不属于管线接口。

#include <QDateTime>
#include <QDebug>
#include <QElapsedTimer>
#include <QString>

#include <memory>

class QSettings;

namespace subtitle {
struct PipelineJob;

namespace detail {
QString testHook(const char *name);                 // 测试钩子的环境变量；正式版恒为空
std::unique_ptr<QSettings> subtitleSettings();
// 流式模型已被删除或换掉时不再请求它。返回 true 表示刚刚去掉。
bool dropStaleStream(PipelineJob &job);

// [SubDiag:finish] 日志：录制结束到字幕写完，每一步的进出时间。
inline QDebug finishLog(quint64 job, const char *event)
{
    return qInfo() << "[SubDiag:finish] utcMs=" << QDateTime::currentMSecsSinceEpoch()
                   << "job=" << job << event;
}
struct FinishTrace {
    quint64 job;
    const char *event;
    QElapsedTimer elapsed;
    FinishTrace(quint64 id, const char *name) : job(id), event(name)
    {
        elapsed.start();
        finishLog(job, event) << "enter";
    }
    ~FinishTrace() { finishLog(job, event) << "exit elapsedMs=" << elapsed.elapsed(); }
};
} // namespace detail
} // namespace subtitle
