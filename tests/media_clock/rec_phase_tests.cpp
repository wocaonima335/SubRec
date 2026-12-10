#include "queue/video_tick_scheduler.h"
#include "subtitle/live/recording_health.h"
#include "subtitle/live/degrade_controller.h"

#include <iostream>
#include <stdexcept>
#include <string>

#define CHECK(x) do { if (!(x)) throw std::runtime_error(std::string(#x) + " line " + std::to_string(__LINE__)); } while (false)
using namespace subtitle;

int main(int argc, char **argv)
{
    try {
        CHECK(argc == 2);
        const AVRational fps = std::string(argv[1]) == "ntsc" ? AVRational{30000, 1001} : AVRational{30, 1};
        VideoTickScheduler scheduler; CHECK(scheduler.configure(fps));
        RecordingEvidenceCollector collector; collector.reset(1);
        RecordingHealthWindow window{DegradeThresholds{}};
        DegradeController controller({});
        auto usAt = [&](int64_t tick) { return av_rescale_q(tick, av_inv_q(fps), AVRational{1, 1000000}); };
        auto feed = [&](int64_t us) {
            const auto stale = scheduler.counters().staleStamp;
            const auto last = scheduler.lastTick(), lastCapture = scheduler.lastCaptureUs();
            const auto d = scheduler.decidePaced(us);
            const auto kind = d.kind == TickDecision::Kind::Lagged ? RecordingSlot::Lagged :
                d.kind == TickDecision::Kind::SlotCollision ?
                    (scheduler.counters().staleStamp != stale ? RecordingSlot::Stale : RecordingSlot::Early) : RecordingSlot::Accept;
            const RecordingSlotContext context{last, lastCapture, usAt(d.tick), usAt(1)};
            collector.observe(us / 1000, us, kind, d.tick, d.skippedTicks, context);
            return d;
        };
        auto sample = [&](int64_t us, double cpu = .4) {
            const auto c = scheduler.counters();
            collector.advance(us / 1000, c.frames, c.slotCollisions + c.laggedTicks, true);
            LoadSample s; s.nowMs = us / 1000; s.hostCpuCores = cpu;
            const auto d = window.evaluate(s, collector.snapshot(), true);
            const auto change = controller.tick(s, d);
            if (change) CHECK(change->first == DegradeLevel::L3Deferred && change->second == "rec");
            return d;
        };
        for (int n = 0; n <= 283; ++n) {
            CHECK(feed(usAt(n)).accepted());
            if (n % 30 == 0) CHECK(!sample(usAt(n)).unhealthy);
        }
        // Rich production context: a phase cycle has zero rec-attributed loss.
        // Synthetic o8-shaped boundary excursion: a frame occupies the next
        // slot early, then a newer frame collides. Ordinary accepts intervene
        // before the one-slot lag; the production collector must pair across them.
        CHECK(feed(usAt(284) - usAt(1) / 2 + 200).tick == 284);
        CHECK(feed(usAt(284) - 40).kind == TickDecision::Kind::SlotCollision);
        for (int n = 285; n <= 292; ++n) CHECK(feed(usAt(n)).accepted());
        CHECK(feed(usAt(293) + usAt(1) / 2 - 6).tick == 293);
        CHECK(feed(usAt(295) + 600).skippedTicks == 1);
        for (int n = 296; n <= 330; ++n) {
            CHECK(feed(usAt(n)).accepted());
            if (n % 30 == 0) CHECK(!sample(usAt(n), .0156406).unhealthy);
        }
        auto d = sample(usAt(330), .0156406);
        CHECK(d.mature && d.averageCpu > .2 && d.validatedDrops == 0 && d.matchedPairs == 1 && d.phaseSlipPairs == 1);
        CHECK(controller.level() == DegradeLevel::L0Live);
        CHECK(scheduler.counters().earlySlot == 1 && scheduler.counters().laggedTicks == 1);
        for (int n = 331; n <= 360; ++n) CHECK(feed(usAt(n)).accepted());
        sample(usAt(360));
        CHECK(feed(usAt(365)).skippedTicks == 4);
        d = sample(usAt(365));
        CHECK(d.unhealthy && d.largestBurst == 4);
        CHECK(controller.level() == DegradeLevel::L3Deferred);
    } catch (const std::exception &e) { std::cerr << e.what() << '\n'; return 1; }
}
