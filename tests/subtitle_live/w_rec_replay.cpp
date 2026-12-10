#include "subtitle/live/recording_health.h"
#include "subtitle/live/degrade_controller.h"
#include <algorithm>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace subtitle;
#define CHECK(x) do { if (!(x)) throw std::runtime_error(std::string(#x) + " line " + std::to_string(__LINE__)); } while (false)
struct Event {
    int index;
    RecordingSlot kind;
    int64_t us, lastCaptureUs, tick, last;
    uint64_t skipped;
};
// Exact slot_event index 1..20 from o8-live-SubRec.log (c79f565), lines 100,
// 132..174. Keep every exceptional timestamp/tick, including long pair gaps.
const std::vector<Event> initialO8{
    {1, RecordingSlot::Stale, 0, 0, 0, 0, 0},
    {2, RecordingSlot::Early, 9466635, 9450206, 284, 284, 0},
    {3, RecordingSlot::Lagged, 9833962, 9783327, 295, 293, 1},
    {4, RecordingSlot::Early, 10966466, 10949844, 329, 329, 0},
    {5, RecordingSlot::Lagged, 11333810, 11266536, 340, 338, 1},
    {6, RecordingSlot::Early, 11366408, 11350128, 341, 341, 0},
    {7, RecordingSlot::Lagged, 11666797, 11600486, 350, 348, 1},
    {8, RecordingSlot::Early, 12466447, 12449813, 374, 374, 0},
    {9, RecordingSlot::Lagged, 12667168, 12633258, 380, 378, 1},
    {10, RecordingSlot::Early, 12766622, 12750251, 383, 383, 0},
    {11, RecordingSlot::Lagged, 12933576, 12899529, 388, 386, 1},
    {12, RecordingSlot::Early, 12999809, 12966671, 390, 390, 0},
    {13, RecordingSlot::Lagged, 13066793, 12999809, 392, 390, 1},
    {14, RecordingSlot::Early, 13933290, 13900126, 418, 418, 0},
    {15, RecordingSlot::Lagged, 16033582, 15999260, 481, 479, 1},
    {16, RecordingSlot::Early, 16066338, 16050148, 482, 482, 0},
    {17, RecordingSlot::Lagged, 16366684, 16299579, 491, 489, 1},
    {18, RecordingSlot::Early, 16566345, 16549778, 497, 497, 0},
    {19, RecordingSlot::Lagged, 17200399, 17165853, 516, 514, 1},
    {20, RecordingSlot::Early, 17266185, 17249435, 518, 518, 0},
};

// Exact later o8 burst, including the intervening early and one-slot events.
const std::vector<Event> burstO8{
    {31, RecordingSlot::Lagged, 90927458, 90793252, 2728, 2723, 4},
    {32, RecordingSlot::Lagged, 91209243, 90927458, 2736, 2728, 7},
    {33, RecordingSlot::Early, 91509566, 91508793, 2745, 2746, 0},
    {34, RecordingSlot::Lagged, 92242974, 92158820, 2767, 2765, 1},
    {35, RecordingSlot::Lagged, 92508997, 92275165, 2775, 2769, 5},
    {36, RecordingSlot::Lagged, 92825844, 92525318, 2785, 2776, 8},
    {37, RecordingSlot::Lagged, 93241477, 93058108, 2797, 2791, 5},
};

struct Replay {
    static constexpr int64_t clockOffsetMs = 100000;
    RecordingEvidenceCollector collector;
    RecordingHealthWindow window{DegradeThresholds{}};
    DegradeController controller{DegradeThresholds{}};
    uint64_t frames = 1, drops = 0, peakPairs = 0, peakLoss = 0;
    int64_t tick = 0, us = 0, nextSampleUs = 1000000, firstTransitionUs = -1;
    bool baseline = false;
    double cpu = .4;
    Replay() { collector.reset(1); }
    void sample(int64_t atUs) {
        const auto now = clockOffsetMs + atUs / 1000;
        collector.advance(now, frames, drops, true);
        LoadSample s; s.nowMs = now; s.hostCpuCores = cpu;
        if (cpu > .2 && atUs == 13000000) s.hostCpuCores = .0156406;
        s.health.videoFrames = frames; s.health.videoTickDrops = drops;
        auto d = window.evaluate(s, collector.snapshot(), baseline);
        peakPairs = std::max(peakPairs, d.matchedPairs);
        peakLoss = std::max(peakLoss, d.validatedDrops);
        if (auto changed = controller.tick(s, d)) {
            CHECK(changed->second == "rec");
            if (firstTransitionUs < 0) firstTransitionUs = atUs;
            std::cout << "rec at mediaUs=" << atUs << " frames=" << double(d.frames)
                      << " raw=" << double(d.rawDrops) << " validated=" << d.validatedDrops
                      << " pairs=" << d.matchedPairs << " buckets=" << d.lossBuckets
                      << " cpu=" << d.averageCpu << " reason=" << d.reason << '\n';
        }
    }
    void before(int64_t atUs) {
        CHECK(atUs >= us);
        while (nextSampleUs <= atUs) { sample(nextSampleUs); nextSampleUs += 1000000; }
    }
    void accept(int64_t atUs, int64_t atTick) {
        before(atUs);
        collector.observe(clockOffsetMs + atUs / 1000, atUs, RecordingSlot::Accept, atTick);
        ++frames; tick = atTick; us = atUs;
        if (frames == 50) {
            CHECK(drops == 1); // The startup stale stamp is outside this baseline.
            baseline = true; sample(atUs);
        }
    }
    void event(const Event &e) {
        // Ordinary frames are synthetic, spaced at approximately 30 fps and
        // interpolated to the next logged lastCaptureUs/lastTick anchor. They
        // do not invent exceptional decisions or change the logged events.
        const auto fromTick = tick, fromUs = us;
        for (auto t = fromTick + 1; t <= e.last; ++t)
            accept(fromUs + (e.lastCaptureUs - fromUs) * (t - fromTick) / (e.last - fromTick), t);
        CHECK(tick == e.last);
        CHECK(e.kind != RecordingSlot::Lagged || e.tick - e.last - 1 == int64_t(e.skipped));
        CHECK(e.kind == RecordingSlot::Lagged || e.tick <= e.last);
        before(e.us);
        const RecordingSlotContext context{e.last, e.lastCaptureUs, (e.tick * 1000000 + 15) / 30, 33333};
        collector.observe(clockOffsetMs + e.us / 1000, e.us, e.kind, e.tick, e.skipped, context);
        drops += e.kind == RecordingSlot::Lagged ? e.skipped : 1;
        if (e.kind == RecordingSlot::Lagged) { ++frames; tick = e.tick; }
        us = e.us;
    }
    void tail(int64_t durationUs = 20000000) {
        const auto end = us + durationUs;
        for (int64_t n = 1, from = us, first = tick; from + n * 1000000 / 30 <= end; ++n)
            accept(from + n * 1000000 / 30, first + n);
        before(end); sample(end);
        std::cout << "end mediaUs=" << end << " raw=" << drops << " peakPairs=" << peakPairs
                  << " peakValidated=" << peakLoss << " level=" << int(controller.level()) << '\n';
    }
};

void fullReplay()
{
    Replay r;
    for (const auto &e : initialO8) r.event(e);
    r.tail();
    CHECK(r.drops == 20);
    CHECK(r.firstTransitionUs < 0 && r.controller.level() == DegradeLevel::L0Live);
    CHECK(r.peakPairs == 9 && r.peakLoss == 1); // Only the unmatched final early expires.
}

void burstReplay(double cpu)
{
    Replay r; r.cpu = cpu;
    r.event(initialO8.front());
    for (const auto &e : burstO8) r.event(e);
    r.tail();
    CHECK(r.drops == 32 && r.peakLoss == 31); // startup + 29 large + 1 small + 1 early.
    CHECK(r.peakPairs == 0);
    CHECK((r.firstTransitionUs > 0) == (cpu > .2));
    if (cpu > .2) CHECK(r.firstTransitionUs == 91000000); // First four-slot burst, no sustain delay.
    CHECK(r.controller.level() == (cpu > .2 ? DegradeLevel::L3Deferred : DegradeLevel::L0Live));
}

struct Probe {
    RecordingEvidenceCollector collector;
    RecordingHealthWindow window{DegradeThresholds{}};
    DegradeController controller{DegradeThresholds{}};
    uint64_t raw = 0;
    Probe() { collector.reset(1); for (int ms = 0; ms <= 10000; ms += 1000) sample(ms); }
    void event(RecordingSlot kind, int64_t us, int64_t tick, uint64_t skipped,
               int64_t previousUs, int64_t lastTick) {
        const RecordingSlotContext c{lastTick, previousUs, (tick * 1000000 + 15) / 30, 33333};
        collector.observe(us / 1000, us, kind, tick, skipped, c);
        raw += kind == RecordingSlot::Lagged ? skipped : kind == RecordingSlot::Accept ? 0 : 1;
    }
    RecordingHealthDecision sample(int64_t ms) {
        collector.advance(ms, ms * 30 / 1000, raw, true);
        LoadSample s; s.nowMs = ms; s.hostCpuCores = .4;
        auto d = window.evaluate(s, collector.snapshot(), true);
        controller.tick(s, d); return d;
    }
};

void unpairedLagged()
{
    Probe p;
    p.event(RecordingSlot::Lagged, 10100000, 303, 1, 10050000, 301);
    p.event(RecordingSlot::Lagged, 10200000, 306, 1, 10150000, 304);
    CHECK(!p.sample(11000).unhealthy);
    p.event(RecordingSlot::Lagged, 11100000, 333, 1, 11050000, 331);
    const auto d = p.sample(12000);
    CHECK(d.validatedDrops == 3 && d.lossBuckets == 2 && d.matchedPairs == 0 && d.unhealthy);
}

void unmatched()
{
    for (auto kind : {RecordingSlot::Early, RecordingSlot::Stale}) {
        Probe p;
        for (int tick : {303, 306, 336}) {
            const auto us = (int64_t(tick) * 1000000 + 15) / 30 - 100;
            p.event(kind, us, tick, 0, kind == RecordingSlot::Early ? us - 16000 : us, tick);
        }
        // Even boundary-qualified early candidates expire; nothing here pairs.
        auto d = p.sample(14000);
        CHECK(d.validatedDrops == 3 && d.lossBuckets == 2 && d.matchedPairs == 0 && d.unhealthy);
    }
}

void phaseBounds()
{
    for (int64_t delay : {2250000, 2251000}) {
        Probe p;
        p.event(RecordingSlot::Early, 10099900, 303, 0, 10083900, 303);
        p.event(RecordingSlot::Accept, 11000000, 330, 0, 10966000, 329);
        const auto lagUs = 10099900 + delay;
        const auto lagTick = (lagUs * 30 + 500000) / 1000000;
        p.event(RecordingSlot::Lagged, lagUs, lagTick, 1, lagUs - 40000, lagTick - 2);
        const auto d = p.sample(13000);
        CHECK(d.phaseSlipPairs == (delay == 2250000 ? 1u : 0u));
        CHECK(d.validatedDrops == (delay == 2250000 ? 0u : 2u));
    }
    // A stale rejection or another early rejection breaks the first cycle.
    for (auto intervening : {RecordingSlot::Stale, RecordingSlot::Early}) {
        Probe p;
        p.event(RecordingSlot::Early, 10099900, 303, 0, 10083900, 303);
        p.event(intervening, 10110000, 303, 0, 10110000, 303);
        p.event(RecordingSlot::Lagged, 10166800, 305, 1, 10110000, 303);
        const auto d = p.sample(13000);
        CHECK(d.phaseSlipPairs == 0 && d.validatedDrops >= 2);
    }
    // No cancellation for backwards-slot stamps, non-boundary candidates, or
    // a long capture gap disguised as a single skipped scheduler slot.
    for (int variant = 0; variant < 3; ++variant) {
        Probe p;
        const auto earlyUs = variant == 1 ? 10090000 : 10099900;
        p.event(RecordingSlot::Early, earlyUs, 303, 0, earlyUs - 16000, variant == 0 ? 304 : 303);
        p.event(RecordingSlot::Lagged, 10166800, 305, 1,
                variant == 2 ? 10000000 : 10110000, 303);
        const auto d = p.sample(13000);
        CHECK(d.phaseSlipPairs == 0 && d.validatedDrops >= 1);
    }
    for (uint64_t skipped : {2, 4, 8}) {
        Probe p;
        p.event(RecordingSlot::Early, 10099900, 303, 0, 10083900, 303);
        p.event(RecordingSlot::Lagged, 10400000, 312, skipped, 10110000, 311 - skipped);
        const auto d = p.sample(13000);
        CHECK(d.phaseSlipPairs == 0 && d.validatedDrops == skipped + 1);
        CHECK(d.unhealthy == (skipped >= 4));
    }
}

void pairRate()
{
    // Exercise pathological dense evidence independently of capture scheduling.
    // The guard must still work when accepted throughput falls below 240.
    for (int period : {33333, 33367}) for (double cpu : {.4, .2}) {
        const auto limit = uint64_t(10000000.0 / period / 3);
        for (const auto pairs : {limit, limit + 1}) {
            RecordingHealthWindow window{DegradeThresholds{}};
            RecordingEvidence e; e.generation = 1; e.running = true; e.nominalPeriodUs = period;
            LoadSample s; s.hostCpuCores = cpu;
            CHECK(!window.evaluate(s, e, true).unhealthy);
            for (uint64_t i = 0; i < pairs; ++i) {
                RecordingLoss loss; loss.atMs = 500 + (i % 10) * 1000;
                loss.raw = 2; loss.pairs = loss.phaseSlipPairs = 1;
                e.losses.push_back(loss);
            }
            s.nowMs = e.observedMs = 10000; e.frames = 200; e.rawDrops = 2 * pairs;
            const auto d = window.evaluate(s, e, true);
            CHECK(d.phaseSlipPairs == pairs && d.matchedPairs == pairs);
            CHECK(d.rateLimitedPairs == (pairs > limit ? pairs : 0));
            CHECK(d.validatedDrops == d.rateLimitedPairs);
            CHECK(d.unhealthy == (pairs > limit && cpu > .2));
            if (d.unhealthy) CHECK(std::string(d.reason) == "pair_rate");
            CHECK(window.evaluate(s, e, true).validatedDrops == d.validatedDrops);
            s.nowMs = e.observedMs = 21000; e.frames = 530;
            CHECK(!window.evaluate(s, e, true).unhealthy); // Old pairs age out.
        }
    }
}

int main(int argc, char **argv) {
    try {
        CHECK(argc == 2); const std::string name = argv[1];
        if (name == "o8_full") fullReplay();
        else if (name == "o8_burst") burstReplay(.4);
        else if (name == "cpu_gate") { burstReplay(.2); burstReplay(.1); burstReplay(0); }
        else if (name == "unpaired_lagged") unpairedLagged();
        else if (name == "unmatched") unmatched();
        else if (name == "phase_bounds") phaseBounds();
        else if (name == "pair_rate") pairRate();
        else CHECK(false);
    } catch (const std::exception &e) { std::cerr << e.what() << '\n'; return 1; }
}
