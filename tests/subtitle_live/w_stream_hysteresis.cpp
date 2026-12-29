// T20 (W): streamLag degradation hysteresis (120 s recovery, 30 s probation with 5 s hold,
// L1 lock after 2nd degrade), covering both tick(LoadSample) and tick(LoadSample, decision).
#include "subtitle/legacy/degrade_controller.h"
#include "subtitle/legacy/recording_health.h"

#include <iostream>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>

using namespace subtitle;
#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(std::string(__FILE__) + ":" + std::to_string(__LINE__) + ": " #expr); } while (false)

namespace {
using Level = DegradeLevel;
using Result = std::optional<std::pair<DegradeLevel, std::string>>;

Result tick(DegradeController &d, const LoadSample &s, bool viaDecision)
{
    RecordingHealthDecision decision;
    decision.unhealthy = false;
    return viaDecision ? d.tick(s, decision) : d.tick(s);
}

LoadSample sample(int64_t now, std::optional<double> streamLag = {}, double lag = 0, double rtf = 0, double cpu = 0)
{
    LoadSample s;
    s.nowMs = now;
    s.lagSec = lag;
    s.rtfEwma = rtf;
    s.sysCpu = cpu;
    s.streamLagSec = streamLag;
    return s;
}

void changed(DegradeController &d, const LoadSample &s, bool viaDecision, Level level, const char *reason)
{
    const auto result = tick(d, s, viaDecision);
    CHECK(result);
    CHECK(result->first == level);
    CHECK(result->second == reason);
    CHECK(d.level() == level);
    CHECK(d.reason() == reason);
}

// Drives a fresh controller through its 1st streamLag degrade at t=10000.
void firstStreamDegrade(DegradeController &d, bool viaDecision)
{
    CHECK(!tick(d, sample(0, 5.0), viaDecision));
    changed(d, sample(10000, 5.0), viaDecision, Level::L1FinalOnly, "streamLag");
}

// Drives a fresh controller through 1st streamLag degrade (t=10000) and 120 s recovery to L0 (t=131000).
void firstDegradeAndRecover(DegradeController &d, bool viaDecision)
{
    firstStreamDegrade(d, viaDecision);
    CHECK(!tick(d, sample(11000), viaDecision));
    CHECK(!tick(d, sample(130999), viaDecision));
    changed(d, sample(131000), viaDecision, Level::L0Live, "lag");
}

void first_degrade(bool viaDecision)
{
    DegradeController d({});
    CHECK(!tick(d, sample(0, 5.0), viaDecision));
    CHECK(!tick(d, sample(9000, 5.0), viaDecision));
    CHECK(!tick(d, sample(9999, 5.0), viaDecision));
    CHECK(d.level() == Level::L0Live);
    changed(d, sample(10000, 5.0), viaDecision, Level::L1FinalOnly, "streamLag");
}

void recover_needs_120s(bool viaDecision)
{
    // Uninterrupted calm period after 1st streamLag degrade: 60 s and 119 s do not recover; 120 s does.
    {
        DegradeController d({});
        firstStreamDegrade(d, viaDecision);
        CHECK(!tick(d, sample(11000), viaDecision));
        CHECK(!tick(d, sample(71000), viaDecision));   // 60 s
        CHECK(!tick(d, sample(130000), viaDecision));  // 119 s
        CHECK(!tick(d, sample(130999), viaDecision));  // 119.999 s
        CHECK(d.level() == Level::L1FinalOnly);
        changed(d, sample(131000), viaDecision, Level::L0Live, "lag"); // 120 s
    }
    // Mid-way lag >= 3 resets the 120 s recovery timer.
    {
        DegradeController d({});
        firstStreamDegrade(d, viaDecision);
        CHECK(!tick(d, sample(11000), viaDecision));
        CHECK(!tick(d, sample(71000), viaDecision));
        CHECK(!tick(d, sample(130000), viaDecision));
        CHECK(!tick(d, sample(130500, {}, 3.0), viaDecision)); // breaks lag < 3
        CHECK(!tick(d, sample(131000), viaDecision));          // restarts here
        CHECK(!tick(d, sample(191000), viaDecision));          // 60 s
        CHECK(!tick(d, sample(250000), viaDecision));          // 119 s
        CHECK(!tick(d, sample(250999), viaDecision));
        changed(d, sample(251000), viaDecision, Level::L0Live, "lag");
    }
    // Uses max(l1l0HoldMs, streamRecoverHoldMs) when l1l0HoldMs is larger.
    {
        DegradeThresholds t;
        t.l1l0HoldMs = 150000;
        t.streamRecoverHoldMs = 120000;
        DegradeController d(t);
        firstStreamDegrade(d, viaDecision);
        CHECK(!tick(d, sample(11000), viaDecision));
        CHECK(!tick(d, sample(131000), viaDecision)); // 120 s not enough
        CHECK(!tick(d, sample(160999), viaDecision));
        changed(d, sample(161000), viaDecision, Level::L0Live, "lag"); // 150 s
    }
}

void probation_5s(bool viaDecision)
{
    // Within 30 s probation (after 10 s min transition interval): 4 s does not degrade, 5 s degrades as 2nd count.
    {
        DegradeController d({});
        firstDegradeAndRecover(d, viaDecision); // probation starts at 131000, ends at 161000
        CHECK(!tick(d, sample(141000, 5.0), viaDecision));
        CHECK(!tick(d, sample(145000, 5.0), viaDecision)); // 4 s
        CHECK(!tick(d, sample(145999, 5.0), viaDecision));
        CHECK(d.level() == Level::L0Live);
        changed(d, sample(146000, 5.0), viaDecision, Level::L1FinalOnly, "streamLag"); // 5 s
        // Count is now 2, so L1 no longer recovers.
        for (int64_t now = 147000; now <= 347000; now += 1000)
            CHECK(!tick(d, sample(now), viaDecision));
        CHECK(d.level() == Level::L1FinalOnly);
    }
    // minTransitionIntervalMs still gates probation degrades right after recovery.
    {
        DegradeController d({});
        firstDegradeAndRecover(d, viaDecision); // last transition at 131000
        CHECK(!tick(d, sample(131000, 5.0), viaDecision));
        CHECK(!tick(d, sample(136000, 5.0), viaDecision)); // 5 s sustained, but only 5 s since transition
        CHECK(!tick(d, sample(140999, 5.0), viaDecision));
        changed(d, sample(141000, 5.0), viaDecision, Level::L1FinalOnly, "streamLag");
    }
    // nullopt mid-probation resets the 5 s timer.
    {
        DegradeController d({});
        firstDegradeAndRecover(d, viaDecision);
        CHECK(!tick(d, sample(141000, 5.0), viaDecision));
        CHECK(!tick(d, sample(145000, 5.0), viaDecision));
        CHECK(!tick(d, sample(145500, std::nullopt), viaDecision));
        CHECK(!tick(d, sample(146000, 5.0), viaDecision)); // restarts here
        CHECK(!tick(d, sample(150999, 5.0), viaDecision));
        changed(d, sample(151000, 5.0), viaDecision, Level::L1FinalOnly, "streamLag");
    }
    // streamLag <= 3.0 mid-probation resets the 5 s timer.
    {
        DegradeController d({});
        firstDegradeAndRecover(d, viaDecision);
        CHECK(!tick(d, sample(141000, 5.0), viaDecision));
        CHECK(!tick(d, sample(145000, 5.0), viaDecision));
        CHECK(!tick(d, sample(145500, 3.0), viaDecision)); // equality breaks streak
        CHECK(!tick(d, sample(146000, 5.0), viaDecision)); // restarts here
        CHECK(!tick(d, sample(150999, 5.0), viaDecision));
        changed(d, sample(151000, 5.0), viaDecision, Level::L1FinalOnly, "streamLag");
    }
}

void probation_expires(bool viaDecision)
{
    // After probation (>= 30 s since recovery), 5 s does not degrade; full 10 s is required.
    {
        DegradeController d({});
        firstDegradeAndRecover(d, viaDecision); // probationSince = 131000, expires at 161000
        CHECK(!tick(d, sample(161000, 5.0), viaDecision));
        CHECK(!tick(d, sample(166000, 5.0), viaDecision)); // 5 s
        CHECK(!tick(d, sample(170999, 5.0), viaDecision)); // 9.999 s
        changed(d, sample(171000, 5.0), viaDecision, Level::L1FinalOnly, "streamLag"); // 10 s
    }
    // Streak starting inside probation but crossing expiry needs the full 10 s hold.
    {
        DegradeController d({});
        firstDegradeAndRecover(d, viaDecision);
        CHECK(!tick(d, sample(158000, 5.0), viaDecision)); // 27 s after recovery
        CHECK(!tick(d, sample(163000, 5.0), viaDecision)); // 5 s elapsed, but 32 s after recovery (expired)
        CHECK(!tick(d, sample(167999, 5.0), viaDecision));
        changed(d, sample(168000, 5.0), viaDecision, Level::L1FinalOnly, "streamLag"); // 10 s
    }
}

void second_degrade_locks_l1(bool viaDecision)
{
    DegradeController d({});
    firstDegradeAndRecover(d, viaDecision);
    CHECK(!tick(d, sample(141000, 5.0), viaDecision));
    changed(d, sample(146000, 5.0), viaDecision, Level::L1FinalOnly, "streamLag"); // count = 2

    // Calm for 600 s in L1: never recovers to L0.
    for (int64_t now = 147000; now <= 747000; now += 1000)
        CHECK(!tick(d, sample(now), viaDecision));
    CHECK(d.level() == Level::L1FinalOnly);

    // L1 -> L2 still works normally.
    CHECK(!tick(d, sample(748000, {}, 25.0), viaDecision));
    CHECK(!tick(d, sample(762999, {}, 25.0), viaDecision));
    changed(d, sample(763000, {}, 25.0), viaDecision, Level::L2CatchUp, "lag");

    // L2 -> L1 still works normally.
    CHECK(!tick(d, sample(764000), viaDecision));
    CHECK(!tick(d, sample(823999), viaDecision));
    changed(d, sample(824000), viaDecision, Level::L1FinalOnly, "lag");

    // Back in L1 after L2 -> L1: still locked, never recovers to L0 over 600 s.
    for (int64_t now = 825000; now <= 1425000; now += 1000)
        CHECK(!tick(d, sample(now), viaDecision));
    CHECK(d.level() == Level::L1FinalOnly);
}

void other_reason_not_counted(bool viaDecision)
{
    for (int kind = 0; kind < 3; ++kind) {
        DegradeController d({});
        const double lag = kind == 0 ? 7.0 : 0.0;
        const double rtf = kind == 1 ? 0.6 : 0.0;
        const double cpu = kind == 2 ? 95.0 : 0.0;
        const char *reason = kind == 0 ? "lag" : kind == 1 ? "rtf" : "sysCpu";

        CHECK(!tick(d, sample(0, {}, lag, rtf, cpu), viaDecision));
        changed(d, sample(10000, {}, lag, rtf, cpu), viaDecision, Level::L1FinalOnly, reason);

        // Baseline 60 s recovery (count is still 0).
        CHECK(!tick(d, sample(11000), viaDecision));
        CHECK(!tick(d, sample(70999), viaDecision));
        changed(d, sample(71000), viaDecision, Level::L0Live, "lag");

        // No probation was activated; subsequent streamLag degrade needs full 10 s.
        CHECK(!tick(d, sample(81000, 5.0), viaDecision));
        CHECK(!tick(d, sample(86000, 5.0), viaDecision)); // 5 s does not trigger
        CHECK(!tick(d, sample(90999, 5.0), viaDecision));
        changed(d, sample(91000, 5.0), viaDecision, Level::L1FinalOnly, "streamLag");

        // This streamLag degrade is still the 1st one, so recovery needs 120 s (not locked).
        CHECK(!tick(d, sample(92000), viaDecision));
        CHECK(!tick(d, sample(152000), viaDecision));  // 60 s
        CHECK(!tick(d, sample(211999), viaDecision));  // 119.999 s
        changed(d, sample(212000), viaDecision, Level::L0Live, "lag");
    }
}

void nullopt_no_timing(bool viaDecision)
{
    // In L0 with count == 0: nullopt never accumulates timing; starts fresh once value arrives.
    {
        DegradeController d({});
        for (int64_t now = 0; now <= 20000; now += 1000)
            CHECK(!tick(d, sample(now, std::nullopt), viaDecision));
        CHECK(!tick(d, sample(21000, 5.0), viaDecision));
        CHECK(!tick(d, sample(30999, 5.0), viaDecision));
        changed(d, sample(31000, 5.0), viaDecision, Level::L1FinalOnly, "streamLag");
    }
    // In L0 during probation: nullopt does not accumulate any head-start; full 5 s starts from first value.
    {
        DegradeController d({});
        firstDegradeAndRecover(d, viaDecision); // probation starts at 131000
        for (int64_t now = 132000; now <= 145000; now += 1000)
            CHECK(!tick(d, sample(now, std::nullopt), viaDecision));
        CHECK(!tick(d, sample(146000, 5.0), viaDecision)); // starts here
        CHECK(!tick(d, sample(150000, 5.0), viaDecision)); // 4 s
        CHECK(!tick(d, sample(150999, 5.0), viaDecision));
        changed(d, sample(151000, 5.0), viaDecision, Level::L1FinalOnly, "streamLag"); // 5 s
    }
}

void force_level_keeps_count(bool viaDecision)
{
    // count == 1: forceLevel(L1, "oom") preserves count (still needs 120 s to recover);
    // forceLevel(L0, "manual") during probation clears probation while preserving count == 1,
    // so next streamLag degrade takes 10 s and increments count to 2 (locking L1).
    {
        DegradeController d({});
        firstStreamDegrade(d, viaDecision); // t=10000, count=1
        d.forceLevel(Level::L1FinalOnly, "oom");
        CHECK(!tick(d, sample(11000), viaDecision));
        CHECK(!tick(d, sample(71000), viaDecision));  // 60 s not enough
        CHECK(!tick(d, sample(130999), viaDecision));
        changed(d, sample(131000), viaDecision, Level::L0Live, "lag"); // enters probation at 131000

        // forceLevel clears probation, keeps count == 1.
        d.forceLevel(Level::L0Live, "manual");
        CHECK(!tick(d, sample(141000, 5.0), viaDecision)); // within 30 s of 131000, past minInterval
        CHECK(!tick(d, sample(146000, 5.0), viaDecision)); // 5 s does NOT trigger (probation cleared)
        CHECK(!tick(d, sample(150999, 5.0), viaDecision));
        changed(d, sample(151000, 5.0), viaDecision, Level::L1FinalOnly, "streamLag"); // count -> 2

        // Locked at L1.
        for (int64_t now = 152000; now <= 752000; now += 1000)
            CHECK(!tick(d, sample(now), viaDecision));
        CHECK(d.level() == Level::L1FinalOnly);
    }
    // count == 1 in L1 -> forceLevel(L0, "manual") directly -> count kept, no probation,
    // next streamLag degrade takes 10 s and locks L1 (count == 2).
    {
        DegradeController d({});
        firstStreamDegrade(d, viaDecision); // t=10000, count=1
        d.forceLevel(Level::L0Live, "manual");
        CHECK(!tick(d, sample(20000, 5.0), viaDecision));
        CHECK(!tick(d, sample(25000, 5.0), viaDecision)); // 5 s does not trigger
        CHECK(!tick(d, sample(29999, 5.0), viaDecision));
        changed(d, sample(30000, 5.0), viaDecision, Level::L1FinalOnly, "streamLag"); // count -> 2
        for (int64_t now = 31000; now <= 631000; now += 1000)
            CHECK(!tick(d, sample(now), viaDecision));
        CHECK(d.level() == Level::L1FinalOnly);
    }
}

void instances_isolated(bool viaDecision)
{
    // Two live instances do not share hysteresis state.
    {
        DegradeController a({}), b({});
        firstDegradeAndRecover(a, viaDecision);
        CHECK(!tick(a, sample(141000, 5.0), viaDecision));
        changed(a, sample(146000, 5.0), viaDecision, Level::L1FinalOnly, "streamLag"); // a locked at count=2

        // b starts clean: lag degrade recovers in 60 s.
        CHECK(!tick(b, sample(0, {}, 7.0), viaDecision));
        changed(b, sample(10000, {}, 7.0), viaDecision, Level::L1FinalOnly, "lag");
        CHECK(!tick(b, sample(11000), viaDecision));
        changed(b, sample(71000), viaDecision, Level::L0Live, "lag");

        // b's 1st streamLag degrade recovers in 120 s (not 60 s, not locked).
        CHECK(!tick(b, sample(81000, 5.0), viaDecision));
        changed(b, sample(91000, 5.0), viaDecision, Level::L1FinalOnly, "streamLag");
        CHECK(!tick(b, sample(92000), viaDecision));
        CHECK(!tick(b, sample(152000), viaDecision));
        changed(b, sample(212000), viaDecision, Level::L0Live, "lag");

        // a remains locked in L1.
        CHECK(!tick(a, sample(147000), viaDecision));
        CHECK(!tick(a, sample(400000), viaDecision));
        CHECK(a.level() == Level::L1FinalOnly);
    }
    // Reconstructing at the exact same address 100 times always resets count to 0.
    {
        alignas(DegradeController) unsigned char storage[sizeof(DegradeController)];
        for (int i = 0; i < 100; ++i) {
            auto *d = new (storage) DegradeController(DegradeThresholds{});
            firstStreamDegrade(*d, viaDecision);
            CHECK(!tick(*d, sample(11000), viaDecision));
            CHECK(!tick(*d, sample(71000), viaDecision)); // 60 s: no recovery
            changed(*d, sample(131000), viaDecision, Level::L0Live, "lag"); // 120 s: recovers (count was 0 -> 1)
            // Drive to count == 2 before destroying so the next iteration must clear stale count.
            CHECK(!tick(*d, sample(141000, 5.0), viaDecision));
            changed(*d, sample(146000, 5.0), viaDecision, Level::L1FinalOnly, "streamLag");
            d->~DegradeController();
        }
    }
    // Heap create/destroy loop 100 times.
    {
        for (int i = 0; i < 100; ++i) {
            auto d = std::make_unique<DegradeController>(DegradeThresholds{});
            firstStreamDegrade(*d, viaDecision);
            CHECK(!tick(*d, sample(11000), viaDecision));
            CHECK(!tick(*d, sample(71000), viaDecision));
            changed(*d, sample(131000), viaDecision, Level::L0Live, "lag");
        }
    }
}

void oscillation_10min(bool viaDecision)
{
    DegradeController d({});
    int l0l1Transitions = 0;
    int l1ToL0Recoveries = 0;

    for (int64_t sec = 0; sec <= 600; ++sec) {
        const Level before = d.level();
        const std::optional<double> streamLag =
            before == Level::L0Live ? std::optional<double>(5.0) : std::nullopt;
        const auto res = tick(d, sample(sec * 1000, streamLag), viaDecision);
        if (res) {
            if (before == Level::L0Live && res->first == Level::L1FinalOnly) {
                CHECK(res->second == "streamLag");
                ++l0l1Transitions;
            } else if (before == Level::L1FinalOnly && res->first == Level::L0Live) {
                CHECK(res->second == "lag");
                ++l0l1Transitions;
                ++l1ToL0Recoveries;
            } else {
                CHECK(false);
            }
        }
    }

    CHECK(l0l1Transitions <= 3);
    CHECK(l1ToL0Recoveries <= 2);
    CHECK(l1ToL0Recoveries == 1);
    CHECK(d.level() == Level::L1FinalOnly);
    CHECK(d.reason() == "streamLag");

    // Continue running up to 1800 s: remains locked at L1 and never returns to L0.
    for (int64_t sec = 601; sec <= 1800; ++sec) {
        CHECK(!tick(d, sample(sec * 1000, std::nullopt), viaDecision));
        CHECK(d.level() == Level::L1FinalOnly);
    }
}

// T22: the production runner (SubtitleJobRunner::level) re-applies each tick() result through
// forceLevel(level, reason) in the same sample. Probation and the L1 lock must survive that echo.
Result runnerTick(DegradeController &d, const LoadSample &s, bool viaDecision)
{
    const auto result = tick(d, s, viaDecision);
    if (result) d.forceLevel(result->first, result->second);
    return result;
}

void runner_echo_keeps_probation(bool viaDecision)
{
    {
        DegradeController d({});
        CHECK(!runnerTick(d, sample(0, 5.0), viaDecision));
        const auto first = runnerTick(d, sample(10000, 5.0), viaDecision);
        CHECK(first && first->first == Level::L1FinalOnly && first->second == "streamLag");
        CHECK(!runnerTick(d, sample(11000), viaDecision));
        CHECK(!runnerTick(d, sample(130999), viaDecision));   // still needs 120 s
        const auto recovered = runnerTick(d, sample(131000), viaDecision);
        CHECK(recovered && recovered->first == Level::L0Live);
        CHECK(!runnerTick(d, sample(141000, 5.0), viaDecision));
        CHECK(!runnerTick(d, sample(145999, 5.0), viaDecision)); // < 5 s
        const auto second = runnerTick(d, sample(146000, 5.0), viaDecision); // 5 s inside probation
        CHECK(second && second->first == Level::L1FinalOnly && second->second == "streamLag");
        for (int64_t now = 147000; now <= 747000; now += 1000)
            CHECK(!runnerTick(d, sample(now), viaDecision));
        CHECK(d.level() == Level::L1FinalOnly);
    }
    // A forceLevel with another reason in the same sample is not an echo and still clears probation.
    {
        DegradeController d({});
        firstDegradeAndRecover(d, viaDecision);
        d.forceLevel(Level::L0Live, "lag");      // echo: keeps probation
        d.forceLevel(Level::L0Live, "manual");   // not an echo: clears probation
        CHECK(!tick(d, sample(141000, 5.0), viaDecision));
        CHECK(!tick(d, sample(146000, 5.0), viaDecision));
        CHECK(!tick(d, sample(150999, 5.0), viaDecision));
        changed(d, sample(151000, 5.0), viaDecision, Level::L1FinalOnly, "streamLag");
    }
    // Same 10-minute oscillation as oscillation_10min, driven the way the runner drives it.
    {
        DegradeController d({});
        int transitions = 0, recoveries = 0;
        for (int64_t sec = 0; sec <= 600; ++sec) {
            const Level before = d.level();
            const auto res = runnerTick(d, sample(sec * 1000,
                before == Level::L0Live ? std::optional<double>(5.0) : std::nullopt), viaDecision);
            if (res) {
                ++transitions;
                if (res->first == Level::L0Live) ++recoveries;
            }
        }
        CHECK(transitions == 3);
        CHECK(recoveries == 1);
        CHECK(d.level() == Level::L1FinalOnly);
    }
}

void both(void (*fn)(bool))
{
    fn(false);
    fn(true);
}
} // namespace

int main(int argc, char **argv)
{
    try {
        CHECK(argc == 2);
        const std::string name = argv[1];
        if (name == "first_degrade") both(first_degrade);
        else if (name == "recover_needs_120s") both(recover_needs_120s);
        else if (name == "probation_5s") both(probation_5s);
        else if (name == "probation_expires") both(probation_expires);
        else if (name == "second_degrade_locks_l1") both(second_degrade_locks_l1);
        else if (name == "other_reason_not_counted") both(other_reason_not_counted);
        else if (name == "nullopt_no_timing") both(nullopt_no_timing);
        else if (name == "force_level_keeps_count") both(force_level_keeps_count);
        else if (name == "instances_isolated") both(instances_isolated);
        else if (name == "oscillation_10min") both(oscillation_10min);
        else if (name == "runner_echo_keeps_probation") both(runner_echo_keeps_probation);
        else CHECK(false);
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
