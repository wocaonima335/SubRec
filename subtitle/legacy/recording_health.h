#pragma once

// Internal recording evidence, separate from the frozen RecorderHealth counters.
// No Qt/FFmpeg dependencies. Producer calls are serialized by the encoder owner;
// snapshots are copied under its mutex and consumed on the subtitle thread.
#include "subtitle/subtitle_types.h"

#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <vector>

namespace subtitle {
struct DegradeThresholds;

enum class RecordingSlot { Accept, Early, Stale, Lagged };
// Source-side scheduler context, expressed in plain time/tick units. Without
// this evidence the older observe overload conservatively retains one loss.
struct RecordingSlotContext {
    int64_t lastTick = -1, lastCaptureUs = -1, slotUs = -1, periodUs = 0;
};
struct RecordingLoss {
    int64_t atMs = 0;
    uint64_t raw = 0, validated = 0, pairs = 0, largestBurst = 0;
    uint64_t phaseSlipPairs = 0;
};
struct RecordingEvidence {
    uint64_t generation = 0, sequence = 0;
    int64_t observedMs = 0;
    uint64_t frames = 0, rawDrops = 0;
    bool running = false;
    int64_t nominalPeriodUs = 0;
    std::vector<RecordingLoss> losses;
};

class RecordingEvidenceCollector {
public:
    void reset(uint64_t generation);
    void observe(int64_t nowMs, int64_t mediaUs, RecordingSlot kind,
                 int64_t tick, uint64_t skipped = 0);
    void observe(int64_t nowMs, int64_t mediaUs, RecordingSlot kind,
                 int64_t tick, uint64_t skipped, const RecordingSlotContext &);
    void advance(int64_t nowMs, uint64_t frames, uint64_t rawDrops, bool running);
    RecordingEvidence snapshot() const;
private:
    struct Pending { int64_t atMs, mediaUs, tick; bool early, phaseSlip; };
    void observeImpl(int64_t nowMs, int64_t mediaUs, RecordingSlot kind,
                     int64_t tick, uint64_t skipped, const RecordingSlotContext *);
    void expire(int64_t nowMs);
    RecordingLoss &loss(int64_t atMs);
    RecordingEvidence m_snapshot;
    std::deque<Pending> m_pending;
    std::map<int64_t, RecordingLoss> m_losses;
};

struct RecordingHealthDecision {
    bool unhealthy = false, mature = false;
    long double frames = 0, rawDrops = 0;
    uint64_t validatedDrops = 0, matchedPairs = 0, lossBuckets = 0, largestBurst = 0;
    uint64_t phaseSlipPairs = 0, rateLimitedPairs = 0;
    long double nominalFrames = 0;
    double averageCpu = 0, latestCpu = 0;
    const char *reason = "baseline";
};

// The richer production path qualifies evidence before allowing the existing
// immediate, latched rec transition. Raw DegradeController::tick is unchanged.
class RecordingHealthWindow {
public:
    explicit RecordingHealthWindow(const DegradeThresholds &);
    void reset();
    RecordingHealthDecision evaluate(const LoadSample &, const RecordingEvidence &, bool eligible);
private:
    int m_windowMs;
    double m_ratio, m_cpu;
    uint64_t m_generation = 0;
    std::optional<int64_t> m_baselineMs;
    std::deque<LoadSample> m_samples;
};
} // namespace subtitle
