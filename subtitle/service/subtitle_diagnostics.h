#pragma once
// Diagnostic extension; leaves the frozen service/runner interfaces untouched.
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

class SubtitleService;
class SubtitleJobRunner;
namespace subtitle {
struct RunnerProgressDiagnostics {
    std::atomic<uint64_t> job{0};
    std::atomic<int64_t> lastProgressUtcMs{0};
    // ---- T14 append (A9): lock-free numeric stream metrics of the active job ----
    // Strings never enter this mirror; streamFallbackReason lives in ServiceDiagnostics.
    std::atomic<uint64_t> streamN{0};           // stream messages accepted by the runner
    std::atomic<double> streamLagMaxSec{0};     // max streamLagSec observed while it had a value
    std::atomic<uint64_t> streamRevisions{0};   // mirror of SubtitleMerger::streamRevisions()
    std::atomic<uint64_t> streamKills{0};       // intentional host restarts to stop a stuck stream (<= 1/job)
};
// Obtain on the runner thread (or before moving it); the shared mirror can then
// be sampled anywhere, including while synchronous file IO blocks the runner.
std::shared_ptr<const RunnerProgressDiagnostics> runnerProgressDiagnostics(const SubtitleJobRunner *runner);
struct ServiceDiagnostics {
    int64_t committed16k = 0, written16k = 0;
    int64_t sampledUtcMs = 0, lastProgressUtcMs = 0;
    // ---- T14 append (A9): plain value snapshot for AutoTest ----
    uint64_t streamN = 0;                       // copied from RunnerProgressDiagnostics for the current job
    double streamLagMaxSec = 0;
    uint64_t streamRevisions = 0;
    uint64_t streamKills = 0;
    std::string streamFallbackReason;           // empty = no fallback; e.g. license / stale / load / fault
    int64_t received16k = 0, fed16k = 0, backlogSamples48k = 0;
    uint64_t splices = 0, lagDropEvents = 0, lagDroppedSamples16k = 0, tapEmergencyDrops = 0;
    double lagSec = 0, rtfEwma = 0;
};
// GUI-thread snapshot. sampledUtcMs identifies stale worker observations.
ServiceDiagnostics serviceDiagnostics(const SubtitleService *service);

} // namespace subtitle
