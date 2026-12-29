// T14 (A5/A6): streamLag in DegradeController::tickImpl, covering both tick entries.
// - streamLagSec absent (or never above threshold): every tick equals the 89902bd controller
//   (legacy/degrade_controller_89902bd), through tick(LoadSample) and tick(LoadSample, decision).
// - streamLagSec present: threshold/hold boundaries, no-value reset, reason priority, minimum
//   interval, L0-only scope, rec precedence; both entries behave identically.
#include "subtitle/legacy/degrade_controller.h"
#include "subtitle/legacy/recording_health.h"
#include "legacy/degrade_controller_89902bd.h"

#include <iostream>
#include <stdexcept>

using namespace subtitle;
namespace legacy = subtitle::legacy_89902bd;
#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(std::string(__FILE__) + ":" + std::to_string(__LINE__) + ": " #expr); } while (false)

namespace {
using Level = DegradeLevel;
using Result = std::optional<std::pair<DegradeLevel, std::string>>;

struct Rng {
    uint64_t state;
    uint32_t next() { state = state * 6364136223846793005ULL + 1442695040888963407ULL; return uint32_t(state >> 33); }
    double uniform(double lo, double hi) { return lo + (hi - lo) * (next() / 2147483648.0); }
    bool chance(int percent) { return next() % 100 < uint32_t(percent); }
};

// Raw entry, or the evidence entry with a decision that never reports rec.
Result tick(DegradeController &d, const LoadSample &s, bool viaDecision, bool recUnhealthy = false)
{
    RecordingHealthDecision decision; decision.unhealthy = recUnhealthy;
    return viaDecision ? d.tick(s, decision) : d.tick(s);
}
LoadSample sample(int64_t now, std::optional<double> streamLag = {}, double lag = 0, double rtf = 0, double cpu = 0)
{
    LoadSample s;
    s.nowMs = now; s.lagSec = lag; s.rtfEwma = rtf; s.sysCpu = cpu; s.streamLagSec = streamLag;
    return s;
}
void changed(DegradeController &d, const LoadSample &s, bool viaDecision, Level level, const char *reason,
             bool recUnhealthy = false)
{
    const auto result = tick(d, s, viaDecision, recUnhealthy);
    CHECK(result); CHECK(result->first == level); CHECK(result->second == reason);
    CHECK(d.level() == level); CHECK(d.reason() == reason);
}

enum class StreamMode { Absent, AtOrBelowThreshold };

// Randomised regimes (calm, lag, rtf, cpu, L2 overflow, recording loss), stale timestamps,
// counter resets and forced levels: the new controller must match the legacy one tick by tick.
void compareWithLegacy(uint64_t seed, bool viaDecision, StreamMode mode)
{
    Rng r{seed};
    legacy::DegradeController a({});
    DegradeController b({});
    int64_t now = 0; uint64_t frames = 0, drops = 0;
    int regime = 0, left = 0, transitions = 0;
    for (int i = 0; i < 12000; ++i) {
        if (left-- <= 0) { regime = int(r.next() % 6); left = 20 + int(r.next() % 100); }
        now += r.chance(3) ? -int64_t(r.next() % 3000) : int64_t(500 + r.next() % 1000);
        LoadSample s;
        s.nowMs = now;
        s.lagSec = regime == 1 ? r.uniform(5, 30) : regime == 4 ? r.uniform(100, 140) : r.uniform(0, 4);
        s.rtfEwma = regime == 2 ? r.uniform(.4, 1.2) : r.uniform(0, .35);
        s.sysCpu = regime == 3 ? r.uniform(85, 100) : r.uniform(10, 80);
        s.hostCpuCores = r.uniform(0, .5);
        frames += 30;
        if (regime == 5 && r.chance(30)) drops += 1 + r.next() % 3;
        if (r.chance(1)) frames = drops = 0;   // capture restart
        s.health.videoFrames = frames; s.health.videoTickDrops = drops;
        if (mode == StreamMode::AtOrBelowThreshold) s.streamLagSec = r.chance(10) ? 3.0 : r.uniform(0, 3.0);
        if (r.chance(2)) {
            const auto level = Level(r.next() % 5);
            a.forceLevel(level, "manual"); b.forceLevel(level, "manual");
        }
        RecordingHealthDecision decision; decision.unhealthy = regime == 5 && r.chance(5);
        const Result ra = viaDecision ? a.tick(s, decision) : a.tick(s);
        const Result rb = viaDecision ? b.tick(s, decision) : b.tick(s);
        CHECK(ra == rb); CHECK(a.level() == b.level()); CHECK(a.reason() == b.reason());
        if (ra) ++transitions;
    }
    CHECK(transitions >= 30);   // the script really exercises the state machine
}

void absent_matches_legacy(bool viaDecision)
{
    for (uint64_t seed : {1ULL, 7ULL, 42ULL, 2026ULL, 0xC0FFEEULL}) {
        compareWithLegacy(seed, viaDecision, StreamMode::Absent);
        compareWithLegacy(seed, viaDecision, StreamMode::AtOrBelowThreshold);
    }
}

void threshold_hold(bool viaDecision)
{
    DegradeController d({});
    auto s = sample(100000, 3.0);
    CHECK(!tick(d, s, viaDecision)); s.nowMs += 10000; CHECK(!tick(d, s, viaDecision));   // equality never times
    s.streamLagSec = 3.01;
    const auto start = ++s.nowMs;
    CHECK(!tick(d, s, viaDecision)); s.nowMs = start + 9999; CHECK(!tick(d, s, viaDecision));
    s.nowMs = start + 10000;
    changed(d, s, viaDecision, Level::L1FinalOnly, "streamLag");
    // Thresholds come from DegradeThresholds.
    DegradeThresholds t; t.l0l1StreamLagSec = 1.0; t.l0l1StreamLagHoldMs = 2000;
    DegradeController tuned(t);
    CHECK(!tick(tuned, sample(50000, 1.5), viaDecision));
    CHECK(!tick(tuned, sample(51999, 1.5), viaDecision));
    changed(tuned, sample(52000, 1.5), viaDecision, Level::L1FinalOnly, "streamLag");
}

void no_value_resets(bool viaDecision)
{
    DegradeController d({});
    CHECK(!tick(d, sample(0, 4.0), viaDecision));
    CHECK(!tick(d, sample(9000, 4.0), viaDecision));
    CHECK(!tick(d, sample(9500), viaDecision));            // no value: no timing, streak cleared
    CHECK(!tick(d, sample(10000, 4.0), viaDecision));      // restarts here
    CHECK(!tick(d, sample(19999, 4.0), viaDecision));
    changed(d, sample(20000, 4.0), viaDecision, Level::L1FinalOnly, "streamLag");
    // A long run without values never degrades, whatever the other inputs below threshold do.
    DegradeController quiet({});
    for (int64_t now = 0; now <= 600000; now += 1000) CHECK(!tick(quiet, sample(now, {}, 5.9, .49, 89), viaDecision));
}

void priority(bool viaDecision)
{
    // Existing reasons keep precedence when they become sustained on the same tick.
    DegradeController lag({});
    CHECK(!tick(lag, sample(0, 4.0, 7), viaDecision));
    changed(lag, sample(10000, 4.0, 7), viaDecision, Level::L1FinalOnly, "lag");
    DegradeController rtf({});
    CHECK(!tick(rtf, sample(0, 4.0, 0, .6), viaDecision));
    changed(rtf, sample(10000, 4.0, 0, .6), viaDecision, Level::L1FinalOnly, "rtf");
    DegradeController cpu({});
    CHECK(!tick(cpu, sample(0, 4.0, 0, 0, 95), viaDecision));
    changed(cpu, sample(10000, 4.0, 0, 0, 95), viaDecision, Level::L1FinalOnly, "sysCpu");
    // streamLag sustained first wins over a lag streak that has not reached its hold.
    DegradeController first({});
    CHECK(!tick(first, sample(0, 4.0), viaDecision));
    CHECK(!tick(first, sample(5000, 4.0, 7), viaDecision));
    changed(first, sample(10000, 4.0, 7), viaDecision, Level::L1FinalOnly, "streamLag");
}

void min_interval(bool viaDecision)
{
    DegradeThresholds t; t.l0l1StreamLagHoldMs = 0;
    DegradeController d(t);
    d.forceLevel(Level::L0Live, "manual");                 // anchored on the first tick
    CHECK(!tick(d, sample(0, 9.0), viaDecision));
    CHECK(!tick(d, sample(9999, 9.0), viaDecision));
    changed(d, sample(10000, 9.0), viaDecision, Level::L1FinalOnly, "streamLag");
}

void l0_only(bool viaDecision)
{
    // In L1 a stream lag neither escalates nor blocks the existing recovery rule (T20 adds
    // the stream-specific recovery hold in the runner); back in L0 it degrades again.
    DegradeController d({});
    d.forceLevel(Level::L1FinalOnly, "streamLag");
    for (int64_t now = 0; now < 60000; now += 1000) CHECK(!tick(d, sample(now, 50.0), viaDecision));
    changed(d, sample(60000, 50.0), viaDecision, Level::L0Live, "lag");
    CHECK(!tick(d, sample(61000, 50.0), viaDecision));
    CHECK(!tick(d, sample(70999, 50.0), viaDecision));
    changed(d, sample(71000, 50.0), viaDecision, Level::L1FinalOnly, "streamLag");
    // L2 ignores it as well.
    DegradeController l2({});
    l2.forceLevel(Level::L2CatchUp, "manual");
    for (int64_t now = 0; now < 60000; now += 1000) CHECK(!tick(l2, sample(now, 50.0, 6), viaDecision));
}

LoadSample withHealth(LoadSample s, uint64_t frames, uint64_t drops, double cores)
{
    s.health.videoFrames = frames; s.health.videoTickDrops = drops; s.hostCpuCores = cores;
    return s;
}

void rec_precedes(bool viaDecision)
{
    DegradeController d({});
    CHECK(!tick(d, withHealth(sample(0, 10.0), 100000, 1000, .3), viaDecision));
    // Raw entry: counters breach the rec rule; evidence entry: the decision says unhealthy.
    changed(d, withHealth(sample(10000, 10.0), 101000, 1003, .3), viaDecision, Level::L3Deferred, "rec",
            viaDecision);
    for (int64_t now = 11000; now < 60000; now += 1000) CHECK(!tick(d, sample(now, 10.0), viaDecision));
}

// With stream values (including above threshold), both entries agree tick by tick.
void entries_equivalent()
{
    for (uint64_t seed : {3ULL, 11ULL, 99ULL}) {
        Rng r{seed};
        DegradeController raw({}), evidence({});
        int64_t now = 0; int regime = 0, left = 0, streamLags = 0;
        for (int i = 0; i < 4000; ++i) {
            if (left-- <= 0) { regime = int(r.next() % 5); left = 15 + int(r.next() % 60); }
            now += r.chance(2) ? -int64_t(r.next() % 2000) : int64_t(500 + r.next() % 1000);
            LoadSample s;
            s.nowMs = now;
            s.lagSec = regime == 1 ? r.uniform(5, 25) : r.uniform(0, 3.5);
            s.rtfEwma = regime == 2 ? r.uniform(.4, 1) : r.uniform(0, .35);
            s.sysCpu = r.uniform(10, 80);
            if (regime == 3) s.streamLagSec = r.uniform(2, 12);
            else if (regime != 4) s.streamLagSec = r.uniform(0, 2);
            if (r.chance(2)) { const auto level = Level(r.next() % 3); raw.forceLevel(level, "manual"); evidence.forceLevel(level, "manual"); }
            const Result a = tick(raw, s, false), b = tick(evidence, s, true);
            CHECK(a == b); CHECK(raw.level() == evidence.level()); CHECK(raw.reason() == evidence.reason());
            if (a && a->second == "streamLag") ++streamLags;
        }
        CHECK(streamLags >= 3);
    }
}

void both(void (*fn)(bool)) { fn(false); fn(true); }
} // namespace

int main(int argc, char **argv)
{
    try {
        CHECK(argc == 2); const std::string name = argv[1];
        if (name == "absent_matches_legacy") both(absent_matches_legacy);
        else if (name == "threshold_hold") both(threshold_hold);
        else if (name == "no_value_resets") both(no_value_resets);
        else if (name == "priority") both(priority);
        else if (name == "min_interval") both(min_interval);
        else if (name == "l0_only") both(l0_only);
        else if (name == "rec_precedes") both(rec_precedes);
        else if (name == "entries_equivalent") entries_equivalent();
        else CHECK(false);
    } catch (const std::exception &e) { std::cerr << e.what() << '\n'; return 1; }
}
