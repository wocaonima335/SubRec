#include "subtitle/legacy/recording_health.h"
#include "subtitle/legacy/degrade_controller.h"

#include <cmath>
#include <iostream>
#include <stdexcept>
#include <string>

using namespace subtitle;
#define CHECK(x) do { if (!(x)) throw std::runtime_error(std::string(#x) + " line " + std::to_string(__LINE__)); } while (false)

struct Rig {
    RecordingEvidenceCollector collector;
    RecordingHealthWindow window{DegradeThresholds{}};
    DegradeController controller{DegradeThresholds{}};
    uint64_t drops = 0;
    Rig() { collector.reset(1); }
    void event(int64_t atMs, RecordingSlot kind, uint64_t skipped = 0, int64_t mediaUs = -1) {
        if (mediaUs < 0) mediaUs = atMs * 1000;
        collector.observe(atMs, mediaUs, kind, mediaUs * 30 / 1000000, skipped);
        drops += kind == RecordingSlot::Lagged ? skipped : kind == RecordingSlot::Accept ? 0 : 1;
    }
    RecordingHealthDecision sample(int64_t now, uint64_t frames, double cpu = .4, bool eligible = true) {
        collector.advance(now, frames, drops, true);
        LoadSample s; s.nowMs = now; s.hostCpuCores = cpu;
        s.health.videoFrames = frames; s.health.videoTickDrops = drops;
        auto d = window.evaluate(s, collector.snapshot(), eligible);
        auto change = controller.tick(s, d);
        if (change) CHECK(change->first == DegradeLevel::L3Deferred && change->second == "rec");
        return d;
    }
    void mature(double cpu = .4) {
        for (int i = 0; i <= 10; ++i) CHECK(!sample(i * 1000, i * 30, cpu).unhealthy);
    }
};

void o8()
{
    Rig r;
    r.event(0, RecordingSlot::Stale);
    CHECK(!r.sample(1000, 20, 1, false).unhealthy);
    // o8 baseline: 50 accepted frames and one startup stale stamp. Unlogged
    // ordinary frame production below is synthetic, not a claimed full trace.
    CHECK(!r.sample(3104, 50).mature);
    for (int ms = 4104; ms <= 9104; ms += 1000) r.sample(ms, 50 + (ms - 3104) * 30 / 1000);
    r.event(9466, RecordingSlot::Early, 0, 9466635);
    r.event(9600, RecordingSlot::Accept);
    // A sampler between the pair must not finalize the pending early candidate.
    CHECK(!r.sample(9700, 247).unhealthy);
    r.event(9833, RecordingSlot::Lagged, 1, 9833962);
    CHECK(!r.sample(10104, 260).unhealthy);
    CHECK(!r.sample(11001, 289, .0156406).mature);
    r.sample(12104, 320);
    auto d = r.sample(13104, 350, .0156406);
    CHECK(d.mature && d.averageCpu > .2 && d.latestCpu == .0156406);
    CHECK(d.frames == 300 && d.rawDrops == 2 && d.validatedDrops == 1 && d.matchedPairs == 1);
    CHECK(d.lossBuckets == 1 && !d.unhealthy);
    CHECK(r.controller.level() == DegradeLevel::L0Live);
    // Same two raw charges satisfy the legacy rule: this regression exercises
    // the new qualification, rather than avoiding the CPU or ratio gate.
    DegradeController raw({});
    LoadSample s; s.hostCpuCores = .4;
    CHECK(!raw.tick(s));
    s.nowMs = 10000; s.health.videoFrames = 300; s.health.videoTickDrops = 2; s.hostCpuCores = .0156406;
    CHECK(raw.tick(s).has_value());
}

void burst(double cpu)
{
    Rig r; r.mature(cpu);
    const uint64_t skipped[] = {4, 7, 5, 8, 5};
    for (int i = 0; i < 5; ++i) r.event(10100 + i * 100, RecordingSlot::Lagged, skipped[i]);
    // Latest CPU deliberately disagrees with history, as in o8. The AND gate
    // must use the window average in both directions.
    const double latest = cpu > .2 ? .0156406 : .9;
    auto d = r.sample(11000, 301, latest); // 29 fewer accepted frames than an uninterrupted run.
    CHECK(d.mature && d.validatedDrops == 29 && d.rawDrops == 29 && d.largestBurst == 8);
    CHECK(std::abs(d.averageCpu - cpu) < 1e-12 && d.latestCpu == latest);
    CHECK(d.unhealthy == (cpu > .2));
    CHECK(r.controller.level() == (cpu > .2 ? DegradeLevel::L3Deferred : DegradeLevel::L0Live));
    if (cpu > .2) {
        for (int i = 12; i <= 40; ++i) r.sample(i * 1000, i * 30 - 29, 0);
        CHECK(r.controller.level() == DegradeLevel::L3Deferred);
    }
    Rig first; first.mature(cpu);
    first.event(10100, RecordingSlot::Lagged, 4);
    CHECK(first.sample(10200, 302, latest).unhealthy == (cpu > .2));
}

void sustained()
{
    Rig r; r.mature();
    r.event(10100, RecordingSlot::Early);
    r.event(10200, RecordingSlot::Stale);
    auto d = r.sample(11000, 328);
    CHECK(d.validatedDrops == 2 && d.lossBuckets == 1 && !d.unhealthy);
    r.event(11100, RecordingSlot::Early);
    d = r.sample(12000, 357);
    CHECK(d.validatedDrops == 3 && d.lossBuckets == 2 && d.unhealthy);
    CHECK(std::string(d.reason) == "sustained_loss");
}

void old_event()
{
    Rig r; r.mature(); r.event(10100, RecordingSlot::Early);
    for (int i = 11; i <= 30; ++i) {
        auto d = r.sample(i * 1000, i * 30 - 1);
        CHECK(!d.unhealthy && d.validatedDrops <= 1 && d.lossBuckets <= 1);
    }
    CHECK(r.controller.level() == DegradeLevel::L0Live);
    // Three losses in one bucket are still not sustained; duplicate snapshots
    // or repeated evaluations cannot turn that bucket into several buckets.
    Rig oneBucket; oneBucket.mature();
    for (int ms : {10100, 10200, 10300}) oneBucket.event(ms, RecordingSlot::Stale);
    for (int i = 11; i <= 18; ++i) {
        auto d = oneBucket.sample(i * 1000, i * 30 - 3);
        CHECK(d.validatedDrops == 3 && d.lossBuckets == 1 && !d.unhealthy);
        CHECK(!oneBucket.sample(i * 1000, i * 30 - 3).unhealthy);
    }
}

void pairing()
{
    Rig r; r.mature();
    r.event(10100, RecordingSlot::Early);
    CHECK(r.sample(10200, 305).validatedDrops == 0);
    r.event(10300, RecordingSlot::Accept);
    r.event(10600, RecordingSlot::Lagged, 1); // Inclusive 500 ms horizon.
    auto d = r.sample(11000, 328);
    CHECK(d.validatedDrops == 1 && d.matchedPairs == 1);
    r.event(11100, RecordingSlot::Early);
    r.event(11601, RecordingSlot::Lagged, 1); // Too late to pair.
    d = r.sample(12000, 356);
    CHECK(d.validatedDrops == 3 && d.matchedPairs == 1 && d.unhealthy);

    Rig large; large.mature();
    large.event(10100, RecordingSlot::Early);
    large.event(10200, RecordingSlot::Lagged, 2);
    d = large.sample(11000, 327);
    CHECK(d.validatedDrops == 3 && d.matchedPairs == 0 && !d.unhealthy);

    Rig stale; stale.mature();
    stale.event(10100, RecordingSlot::Stale);
    stale.event(10300, RecordingSlot::Lagged, 1);
    d = stale.sample(11000, 328);
    CHECK(d.validatedDrops == 2 && d.matchedPairs == 0);
}

void boundaries()
{
    Rig r;
    r.sample(0, 0); r.event(100, RecordingSlot::Lagged, 4);
    CHECK(!r.sample(9999, 295).unhealthy);
    CHECK(r.sample(10000, 296).unhealthy);

    Rig low;
    low.sample(0, 0);
    low.event(1100, RecordingSlot::Stale); low.event(2100, RecordingSlot::Lagged, 2);
    auto d = low.sample(10000, 239);
    CHECK(d.mature && d.validatedDrops == 3 && !d.unhealthy);
    CHECK(std::string(d.reason) == "minimum_frames");
    // Large gaps do not disappear just because throughput is below the floor.
    low.event(10100, RecordingSlot::Lagged, 4);
    CHECK(low.sample(11000, 240).unhealthy);

    Rig reset; reset.mature(); reset.collector.reset(2); reset.drops = 0;
    reset.event(10100, RecordingSlot::Lagged, 4);
    CHECK(!reset.sample(11000, 10).mature);
    CHECK(!reset.sample(20000, 280).mature);
    CHECK(reset.sample(21000, 310).mature);
    LoadSample s; s.nowMs = 25000; s.hostCpuCores = .4;
    auto stale = reset.window.evaluate(s, reset.collector.snapshot(), true);
    CHECK(!stale.unhealthy && std::string(stale.reason) == "ineligible");
}

int main(int argc, char **argv)
{
    try {
        CHECK(argc == 2); const std::string name = argv[1];
        if (name == "o8") o8();
        else if (name == "burst") burst(.4);
        else if (name == "cpu_gate") { burst(.2); burst(.1); burst(0); }
        else if (name == "sustained") sustained();
        else if (name == "old_event") old_event();
        else if (name == "pairing") pairing();
        else if (name == "boundaries") boundaries();
        else CHECK(false);
    } catch (const std::exception &e) { std::cerr << e.what() << '\n'; return 1; }
}
