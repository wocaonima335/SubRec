#include "queue/video_tick_scheduler.h"
#include "subtitle/legacy/recording_health.h"
#include "subtitle/legacy/degrade_controller.h"

#include <algorithm>
#include <cstdlib>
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
        if (std::string(argv[1]) == "beat") {
            int64_t nearestUs = usAt(1), farthestUs = 0, maxSingleLagGapUs = 0;
            for (int64_t frame = 0; frame <= 30 * 30; ++frame) {
                const auto cycle = frame / 30, phase = frame % 30;
                int64_t vsync = frame * 2, jitterUs = 0;
                switch (phase) {
                case 1: case 5: --vsync; break;
                case 2: vsync -= 2; jitterUs = 1000; break;
                case 3:
                    vsync -= 2 + cycle % 2;
                    jitterUs = (cycle % 2 ? 1 : -1) * (100 + 7900 * (cycle / 2) / 14);
                    break;
                case 4: vsync -= 2; break;
                case 6: jitterUs = 1000; break;
                }
                if (cycle == 10) {
                    if (phase == 2) {
                        --vsync; jitterUs = 100;
                    } else if (phase == 3) {
                        vsync += 2; jitterUs = 100;
                    } else if (phase == 4) {
                        vsync += 2;
                    }
                }
                const auto captureUs = av_rescale_q(vsync, AVRational{1, 60}, AVRational{1, 1000000}) + jitterUs;
                const auto previousCaptureUs = scheduler.lastCaptureUs();
                const auto decision = feed(captureUs);
                if (decision.kind == TickDecision::Kind::Lagged && decision.skippedTicks == 1 &&
                    previousCaptureUs != AV_NOPTS_VALUE)
                    maxSingleLagGapUs = std::max(maxSingleLagGapUs, captureUs - previousCaptureUs);
                if (decision.kind == TickDecision::Kind::SlotCollision) {
                    const auto distanceUs = usAt(decision.tick) - captureUs;
                    CHECK(distanceUs >= 0 && distanceUs <= usAt(1) / 2);
                    nearestUs = std::min(nearestUs, distanceUs);
                    farthestUs = std::max(farthestUs, distanceUs);
                }
                const auto received = frame + 1, used = scheduler.lastTick() + 1;
                CHECK(std::abs(received - used) <= 1);
                if (phase == 0) {
                    const auto health = sample(captureUs, .25);
                    CHECK(!health.unhealthy && controller.level() == DegradeLevel::L0Live);
                    if (frame >= 300) CHECK(health.mature && health.phaseSlipPairs > 0 && health.validatedDrops == 0);
                }
            }
            CHECK(nearestUs <= 100 && farthestUs >= usAt(1) / 2 - 100);
            CHECK(maxSingleLagGapUs > 2 * usAt(1) + usAt(1) / 16 &&
                  maxSingleLagGapUs <= 3 * usAt(1) + usAt(1) / 16);
            CHECK(scheduler.counters().earlySlot == 30 && scheduler.counters().laggedTicks == 30);
            return 0;
        }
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
