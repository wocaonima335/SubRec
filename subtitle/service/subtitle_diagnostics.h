#pragma once
// Diagnostic extension; leaves the frozen service/runner interfaces untouched.
#include <atomic>
#include <cstdint>
#include <memory>

class SubtitleService;
class SubtitleJobRunner;
namespace subtitle {
struct RunnerProgressDiagnostics {
    std::atomic<uint64_t> job{0};
    std::atomic<int64_t> lastProgressUtcMs{0};
};
// Obtain on the runner thread (or before moving it); the shared mirror can then
// be sampled anywhere, including while synchronous file IO blocks the runner.
std::shared_ptr<const RunnerProgressDiagnostics> runnerProgressDiagnostics(const SubtitleJobRunner *runner);
struct ServiceDiagnostics {
    int64_t committed16k = 0, written16k = 0;
    int64_t sampledUtcMs = 0, lastProgressUtcMs = 0;
};
// GUI-thread snapshot. sampledUtcMs identifies stale worker observations.
ServiceDiagnostics serviceDiagnostics(const SubtitleService *service);

} // namespace subtitle
