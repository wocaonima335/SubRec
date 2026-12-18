#include "subtitle/live/recording_health.h"
#include "subtitle/live/degrade_controller.h"

#include <algorithm>
#include <set>

namespace subtitle {
namespace {
constexpr int64_t pairHorizonMs = 500;
// o8's otherwise ordinary phase cycles include 634 ms and 2100.292 ms gaps
// between exceptional events. Only a proven filled-slot boundary candidate
// can wait this long; any intervening loss breaks that cycle.
constexpr int64_t phaseHorizonMs = 2250;
// PC3 T24: early stamps were 0–16.4 ms from the slot boundary; median
// early-to-lagged intervals ranged from 0.22 to 0.96 s across runs.
constexpr int64_t pairWindowMs = 5000;
constexpr int64_t retainedMs = 12000; // 10 s window plus transport/pairing margin.
constexpr uint64_t minimumFrames = 240;
}

void RecordingEvidenceCollector::reset(uint64_t generation)
{
    m_snapshot = {}; m_snapshot.generation = generation;
    m_pending.clear(); m_losses.clear();
}

RecordingLoss &RecordingEvidenceCollector::loss(int64_t atMs)
{
    auto &entry = m_losses[atMs]; entry.atMs = atMs; return entry;
}

void RecordingEvidenceCollector::expire(int64_t nowMs)
{
    for (auto it = m_pending.begin(); it != m_pending.end();) {
        if (nowMs - it->atMs > (it->phaseSlip ? pairWindowMs : pairHorizonMs)) {
            ++loss(it->atMs).validated;
            it = m_pending.erase(it);
        } else ++it;
    }
    while (!m_losses.empty() && m_losses.begin()->first <= nowMs - retainedMs)
        m_losses.erase(m_losses.begin());
}

void RecordingEvidenceCollector::observe(int64_t nowMs, int64_t mediaUs,
                                         RecordingSlot kind, int64_t tick, uint64_t skipped)
{
    observeImpl(nowMs, mediaUs, kind, tick, skipped, nullptr);
}

void RecordingEvidenceCollector::observe(int64_t nowMs, int64_t mediaUs,
                                         RecordingSlot kind, int64_t tick, uint64_t skipped,
                                         const RecordingSlotContext &context)
{
    observeImpl(nowMs, mediaUs, kind, tick, skipped, &context);
}

void RecordingEvidenceCollector::observeImpl(int64_t nowMs, int64_t mediaUs,
                                             RecordingSlot kind, int64_t tick, uint64_t skipped,
                                             const RecordingSlotContext *context)
{
    expire(nowMs);
    if (context && context->periodUs > 0) m_snapshot.nominalPeriodUs = context->periodUs;
    if (kind == RecordingSlot::Accept) return;
    auto &entry = loss(nowMs);
    if (context) {
        const bool early = kind == RecordingSlot::Early;
        if (early || kind == RecordingSlot::Stale) {
            ++entry.raw;
            const bool forgivable = early && context->periodUs > 0 && tick == context->lastTick &&
                context->lastCaptureUs >= 0 && mediaUs > context->lastCaptureUs &&
                mediaUs - context->lastCaptureUs <= context->periodUs;
            if (!forgivable) {
                ++entry.validated;
                return;
            }
        } else {
            entry.raw += skipped;
            entry.largestBurst = std::max(entry.largestBurst, skipped);
            const bool consecutiveSlotGap = skipped == 1 && context->periodUs > 0 &&
                tick == context->lastTick + 2 && context->lastCaptureUs >= 0 && mediaUs > context->lastCaptureUs &&
                mediaUs - context->lastCaptureUs <= 2 * context->periodUs + context->periodUs / 16;
            if (!consecutiveSlotGap) {
                entry.validated += skipped;
                if (skipped >= 2) {
                    for (const auto &pending : m_pending) ++loss(pending.atMs).validated;
                    m_pending.clear();
                }
                return;
            }
        }
        const auto match = std::find_if(m_pending.begin(), m_pending.end(), [&](const Pending &pending) {
            if (!pending.phaseSlip || pending.early == early || pending.atMs > nowMs) return false;
            return early ? pending.tick <= tick : pending.tick < tick && pending.mediaUs < mediaUs;
        });
        if (match != m_pending.end()) {
            ++entry.pairs;
            ++entry.phaseSlipPairs;
            m_pending.erase(match);
            return;
        }
        if (m_pending.size() == 512) {
            ++loss(m_pending.front().atMs).validated;
            m_pending.pop_front();
        }
        m_pending.push_back({nowMs, mediaUs, tick, early, true});
        return;
    }
    if (kind == RecordingSlot::Early || kind == RecordingSlot::Stale) {
        if (context) {
            // A second rejection is another loss, not an ordinary accept in
            // the same phase cycle. Never pair through it.
            for (const auto &p : m_pending) ++loss(p.atMs).validated;
            m_pending.clear();
        }
        ++entry.raw;
        // Bound memory even for a pathological burst of duplicate timestamps.
        // Overflow is charged conservatively, never discarded or cancelled.
        if (m_pending.size() == 512) {
            ++loss(m_pending.front().atMs).validated;
            m_pending.pop_front();
        }
        // Some o8 early events arrive nearly one period
        // after their predecessors. They still sit just before the already
        // occupied slot boundary (within 1/32 period), so a short delta alone
        // is not the criterion. Never forgive a stale or backwards-slot stamp.
        const bool phase = context && kind == RecordingSlot::Early && context->periodUs > 0 &&
            tick == context->lastTick && context->lastCaptureUs >= 0 && mediaUs > context->lastCaptureUs &&
            mediaUs - context->lastCaptureUs <= context->periodUs && context->slotUs >= mediaUs &&
            context->slotUs - mediaUs <= context->periodUs / 32;
        m_pending.push_back({nowMs, mediaUs, tick, kind == RecordingSlot::Early, phase});
        return;
    }
    entry.raw += skipped;
    entry.validated += skipped;
    entry.largestBurst = std::max(entry.largestBurst, skipped);
    if (skipped == 1) {
        const auto match = std::find_if(m_pending.begin(), m_pending.end(), [&](const Pending &p) {
            const auto horizon = p.phaseSlip ? phaseHorizonMs : pairHorizonMs;
            const bool consecutiveSlotGap = !p.phaseSlip || (context && context->periodUs > 0 &&
                tick == context->lastTick + 2 && context->lastCaptureUs >= 0 && mediaUs > context->lastCaptureUs &&
                mediaUs - context->lastCaptureUs <= 2 * context->periodUs + context->periodUs / 16);
            return p.early && mediaUs > p.mediaUs && mediaUs - p.mediaUs <= horizon * 1000 &&
                   tick > p.tick && nowMs >= p.atMs && nowMs - p.atMs <= horizon && consecutiveSlotGap;
        });
        if (match != m_pending.end()) {
            // Without source-side phase evidence, preserve the conservative case:
            // The skipped slot remains one real residual loss. Only the duplicate
            // charge for its early candidate is removed; no coverage is invented.
            if (match->phaseSlip) {
                // For rec attribution, the extra candidate and empty slot form
                // one bounded capture-clock phase cycle, not ASR starvation.
                // Raw drops and pair diagnostics remain intact. Dense cycles
                // are charged back by the window's nominal-rate guard below.
                --entry.validated;
                ++entry.phaseSlipPairs;
            }
            ++entry.pairs;
            m_pending.erase(match);
        }
    }
    // A large gap is never paired. Close any earlier candidates so they cannot
    // later match an unrelated one-slot gap on the far side of this disturbance.
    if (skipped >= 2 || context) {
        for (const auto &p : m_pending) ++loss(p.atMs).validated;
        m_pending.clear();
    }
}

void RecordingEvidenceCollector::advance(int64_t nowMs, uint64_t frames,
                                         uint64_t rawDrops, bool running)
{
    expire(nowMs);
    if (!running) {
        for (const auto &p : m_pending) ++loss(p.atMs).validated;
        m_pending.clear();
    }
    m_snapshot.observedMs = nowMs;
    m_snapshot.frames = frames; m_snapshot.rawDrops = rawDrops;
    m_snapshot.running = running; ++m_snapshot.sequence;
}

RecordingEvidence RecordingEvidenceCollector::snapshot() const
{
    auto result = m_snapshot;
    result.losses.reserve(m_losses.size());
    for (const auto &[time, entry] : m_losses) result.losses.push_back(entry);
    return result;
}

RecordingHealthWindow::RecordingHealthWindow(const DegradeThresholds &t)
    : m_windowMs(t.recWindowMs), m_ratio(t.recDropFrameRatio), m_cpu(t.recHostCpuCores) {}

void RecordingHealthWindow::reset()
{
    m_baselineMs.reset(); m_samples.clear(); m_generation = 0;
}

RecordingHealthDecision RecordingHealthWindow::evaluate(const LoadSample &s,
                                                        const RecordingEvidence &e, bool eligible)
{
    RecordingHealthDecision d; d.latestCpu = s.hostCpuCores;
    if (!m_samples.empty() && s.nowMs < m_samples.back().nowMs) {
        d.reason = "out_of_order"; return d;
    }
    if (!eligible || !e.running || !e.generation || e.observedMs > s.nowMs ||
        s.nowMs - e.observedMs > 2000) {
        reset(); d.reason = "ineligible"; return d;
    }
    if (m_generation != e.generation || (!m_samples.empty() &&
        (e.frames < m_samples.back().health.videoFrames || e.rawDrops < m_samples.back().health.videoTickDrops)))
        reset();
    if (!m_baselineMs) { m_baselineMs = s.nowMs; m_generation = e.generation; }
    LoadSample sample = s;
    sample.health.videoFrames = e.frames; sample.health.videoTickDrops = e.rawDrops;
    if (!m_samples.empty() && m_samples.back().nowMs == s.nowMs) m_samples.pop_back();
    m_samples.push_back(sample);
    const auto cutoff = s.nowMs - m_windowMs;
    while (m_samples.size() > 1 && m_samples[1].nowMs <= cutoff) m_samples.pop_front();
    if (m_samples.size() < 2 || cutoff < *m_baselineMs || m_samples.front().nowMs > cutoff)
        return d;
    d.mature = true;
    const auto &first = m_samples[0], &second = m_samples[1];
    const long double fraction = static_cast<long double>(cutoff - first.nowMs) / (second.nowMs - first.nowMs);
    d.frames = static_cast<long double>(e.frames - first.health.videoFrames) -
               fraction * (second.health.videoFrames - first.health.videoFrames);
    d.rawDrops = static_cast<long double>(e.rawDrops - first.health.videoTickDrops) -
                 fraction * (second.health.videoTickDrops - first.health.videoTickDrops);
    long double cpuMs = 0;
    for (std::size_t i = 1; i < m_samples.size(); ++i) {
        const auto &left = m_samples[i - 1], &right = m_samples[i];
        cpuMs += left.hostCpuCores * (right.nowMs - std::max(cutoff, left.nowMs));
    }
    d.averageCpu = double(cpuMs / m_windowMs);
    std::set<int64_t> buckets, phaseBuckets;
    for (const auto &loss : e.losses) {
        if (loss.atMs <= cutoff || loss.atMs > s.nowMs) continue;
        d.validatedDrops += loss.validated; d.matchedPairs += loss.pairs;
        d.phaseSlipPairs += loss.phaseSlipPairs;
        d.largestBurst = std::max(d.largestBurst, loss.largestBurst);
        if (loss.validated) buckets.insert((loss.atMs - *m_baselineMs) / 1000);
        if (loss.phaseSlipPairs) phaseBuckets.insert((loss.atMs - *m_baselineMs) / 1000);
    }
    d.nominalFrames = e.nominalPeriodUs > 0 ? static_cast<long double>(m_windowMs) * 1000 / e.nominalPeriodUs : 0;
    // More than one phase cycle per three nominal frames is a rate problem,
    // not sparse phase jitter (~100 pairs/10 s at 30 fps). Charge ALL forgiven
    // pairs back, with their original event buckets; repeated snapshots do not
    // add losses. This also avoids hiding low throughput behind minimumFrames.
    if (d.nominalFrames > 0 && d.phaseSlipPairs > d.nominalFrames / 3) {
        d.rateLimitedPairs = d.phaseSlipPairs;
        d.validatedDrops += d.rateLimitedPairs;
        buckets.insert(phaseBuckets.begin(), phaseBuckets.end());
    }
    d.lossBuckets = buckets.size();
    // Large lagged gaps bypass the small-disturbance minimum frame count, but
    // still require maturity, a positive denominator, ratio and ASR CPU gates.
    // A zero-progress/holdover-only detector is a separate follow-up; no stalled
    // frames or synthetic denominator are invented by this evidence policy.
    const bool burst = d.largestBurst >= 4;
    if (d.frames <= 0) d.reason = "no_frames";
    else if (!burst && !d.rateLimitedPairs && d.frames < minimumFrames) d.reason = "minimum_frames";
    else if (!burst && (d.validatedDrops < 3 || d.lossBuckets < 2)) d.reason = "small_disturbance";
    else if (!(d.validatedDrops / d.frames > m_ratio)) d.reason = "ratio";
    else if (!(d.averageCpu > m_cpu)) d.reason = "cpu";
    else { d.unhealthy = true; d.reason = burst ? "burst" : d.rateLimitedPairs ? "pair_rate" : "sustained_loss"; }
    return d;
}
} // namespace subtitle
