#pragma once
// Diagnostic extension; leaves the frozen service/runner interfaces untouched.
#include <atomic>
#include <memory>
#include <QDateTime>
#include <QDebug>
#include <QElapsedTimer>

class SubtitleService;
class SubtitleJobRunner;
namespace subtitle {
struct RunnerProgressDiagnostics {
    std::atomic<quint64> job{0};
    std::atomic<qint64> lastProgressUtcMs{0};
};
// Obtain on the runner thread (or before moving it); the shared mirror can then
// be sampled anywhere, including while synchronous file IO blocks the runner.
std::shared_ptr<const RunnerProgressDiagnostics> runnerProgressDiagnostics(const SubtitleJobRunner *runner);
struct ServiceDiagnostics {
    qint64 committed16k = 0, written16k = 0;
    qint64 sampledUtcMs = 0, lastProgressUtcMs = 0;
};
// GUI-thread snapshot. sampledUtcMs identifies stale worker observations.
ServiceDiagnostics serviceDiagnostics(const SubtitleService *service);

inline QDebug finishLog(quint64 job, const char *event)
{
    return qInfo() << "[SubDiag:finish] utcMs=" << QDateTime::currentMSecsSinceEpoch()
                   << "job=" << job << event;
}
struct FinishTrace {
    quint64 job;
    const char *event;
    QElapsedTimer elapsed;
    FinishTrace(quint64 id, const char *name) : job(id), event(name) {
        elapsed.start(); finishLog(job, event) << "enter";
    }
    ~FinishTrace() { finishLog(job, event) << "exit elapsedMs=" << elapsed.elapsed(); }
};
} // namespace subtitle
