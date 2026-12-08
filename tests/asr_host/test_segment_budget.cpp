// SegmentStateMachine 的 O8 partial 解码预算（kPartialDecodeBudget）进程内单元测试。
// 直接驱动状态机：committed16k / nowMs 由用例给出，不起子进程、不 sleep。
// 预算条件（segment_state_machine.cpp next()）：本段已花 + 上一次耗时 ≤ 0.25 × 段内已提交音频 ms。

#include "test_framework.h"

#include "host_runtime.h"

#include "subtitle/subtitle_types.h"

#include <cstdint>
#include <limits>

using namespace asrhost;
using namespace subtitle;

namespace {

using Act = SegmentStateMachine::Action;

constexpr int64_t ms16k(int64_t ms) { return ms * kAsrSamplesPerMs; }

SegmentStateMachine makeSsm(int partialIntervalMs, int maxSegmentMs)
{
    LiveConfig live;
    live.partialIntervalMs = partialIntervalMs;
    live.maxSegmentMs = maxSegmentMs;
    SegmentStateMachine ssm;
    ssm.configure(live, 0, 0);
    return ssm;
}

void expectNone(SegmentStateMachine &ssm, int64_t committed16k, int64_t nowMs, const char *what)
{
    CHECK_MSG(ssm.next(committed16k, nowMs, false).kind == Act::None, what);
}

void expectPartial(SegmentStateMachine &ssm, int64_t committed16k, int64_t nowMs, SegId id,
                   int64_t b16k, const char *what)
{
    const Act a = ssm.next(committed16k, nowMs, false);
    CHECK_MSG(a.kind == Act::Partial, what);
    CHECK(a.id == id);
    CHECK(a.b16k == b16k);
    CHECK(a.e16k == committed16k);
}

} // namespace

// 1. 新段武装后过 interval，第一次 partial 不受预算影响（尚无计费）；≤0 / NaN 的耗时不计费。
TEST(ssm_budget_first_partial)
{
    SegmentStateMachine ssm = makeSsm(100, 0);
    ssm.onSpeechStart(0);
    // 段内只有 1 ms 音频（预算 0.25 ms）：已花 0 + 上次 0 ≤ 0.25，照常发出。
    expectNone(ssm, ms16k(1), 0, "first next() only arms");
    expectNone(ssm, ms16k(1), 99, "before interval");
    expectPartial(ssm, ms16k(1), 100, 0, 0, "first partial is not held back by the budget");

    ssm.onPartialDecoded(0, 0.0);
    ssm.onPartialDecoded(0, -5.0);
    ssm.onPartialDecoded(0, std::numeric_limits<double>::quiet_NaN());
    ssm.onPartialDecoded(0, 0.3);   // 已花 0.3，上次 0.3 → 需要 ≥ 2.4 ms 音频
    // 若 -5 被计入，2 ms 时就会放行；若 NaN 被计入，比较恒为假，3 ms 时仍推迟。
    expectNone(ssm, ms16k(2), 200, "over budget (0.6 > 0.5)");
    expectPartial(ssm, ms16k(3), 201, 0, 0, "only positive decodeMs is billed (0.6 <= 0.75)");
}

// 2. 超预算时到点的 partial 推迟（返回 None）且不重排计时；音频增长到预算够了，同一次武装直接发出。
//    下一次的估计用「上一次」耗时；final 不受预算影响。
TEST(ssm_budget_defers)
{
    SegmentStateMachine ssm = makeSsm(100, 0);
    ssm.onSpeechStart(0);
    expectNone(ssm, ms16k(1000), 0, "arm");
    expectPartial(ssm, ms16k(1000), 100, 0, 0, "partial #1");   // 下次到点 200
    ssm.onPartialDecoded(0, 200.0);   // 已花 200，上次 200 → 需要 ≥ 1600 ms 音频

    expectNone(ssm, ms16k(1100), 200, "due but over budget (400 > 275)");
    expectNone(ssm, ms16k(1500), 250, "still over budget (400 > 375)");
    expectNone(ssm, ms16k(1599), 255, "just below budget (400 > 399.75)");
    // 260 < 250 + 100：若推迟时重排了计时，这里不会到点。
    expectPartial(ssm, ms16k(1600), 260, 0, 0, "budget met (400 <= 400) on the same arming");

    ssm.onPartialDecoded(0, 40.0);    // 已花 240，上次 40 → 需要 ≥ 1120 ms
    // 若按首次 / 最大耗时估计（240 + 200 = 440 > 425）这里会推迟。
    expectPartial(ssm, ms16k(1700), 360, 0, 0, "estimate uses the last decode (280 <= 425)");

    ssm.onPartialDecoded(0, 300.0);   // 已花 540，上次 300 → 需要 ≥ 3360 ms
    expectNone(ssm, ms16k(3359), 460, "over budget again (840 > 839.75)");
    expectPartial(ssm, ms16k(3360), 461, 0, 0, "budget met again (840 <= 840)");

    ssm.onPartialDecoded(0, 100000.0);
    ssm.onSpeechEnd(ms16k(3400));
    const Act f = ssm.next(ms16k(3400), 462, false);
    CHECK_MSG(f.kind == Act::Final, "final is not subject to the partial budget");
    CHECK(f.id == 0 && f.b16k == 0 && f.e16k == ms16k(3400) && !f.forcedCut);
    CHECK(ssm.idle());
}

// 3. maxSegment 强切后新 id 的预算从 0 开始；对旧 id 迟到的 onPartialDecoded 不计入新段。
//    VAD 封口后重开的新段同样清零。
TEST(ssm_budget_resets_on_new_segment)
{
    SegmentStateMachine ssm = makeSsm(100, 1000);
    ssm.onSpeechStart(0);
    expectNone(ssm, ms16k(100), 0, "arm seg 0");
    expectPartial(ssm, ms16k(100), 100, 0, 0, "seg 0 partial");
    ssm.onPartialDecoded(0, 5000.0);
    expectNone(ssm, ms16k(200), 200, "seg 0 over budget");

    const Act cut = ssm.next(ms16k(1000), 300, false);
    CHECK_MSG(cut.kind == Act::Final && cut.forcedCut, "maxSegment forced cut");
    CHECK(cut.id == 0 && cut.e16k == ms16k(1000));
    // 新段尚未进入 partial 分支时到达的旧段计费：记在旧段名下，换段时被清掉。
    ssm.onPartialDecoded(0, 5000.0);

    expectNone(ssm, ms16k(1100), 310, "arm seg 1");
    // 新段预算已建立后到达的旧段计费：按 id 忽略。
    ssm.onPartialDecoded(0, 5000.0);
    // 段 1 只有 100 ms 音频（预算 25 ms）：任何旧段计费漏进来都会推迟这次 partial。
    expectPartial(ssm, ms16k(1100), 410, 1, ms16k(1000), "seg 1 budget starts from zero");

    ssm.onPartialDecoded(1, 5000.0);
    ssm.onSpeechEnd(ms16k(1200));
    const Act f1 = ssm.next(ms16k(1200), 420, false);
    CHECK(f1.kind == Act::Final && f1.id == 1 && !f1.forcedCut);
    ssm.onPartialDecoded(1, 5000.0);   // 段 1 已封口后的迟到计费

    ssm.onSpeechStart(ms16k(1500));
    expectNone(ssm, ms16k(1600), 500, "arm seg 2");
    expectPartial(ssm, ms16k(1600), 600, 2, ms16k(1500), "seg 2 after VAD reopen starts from zero");
}

// 4. setPartialIntervalMs(0)（setLevel 关 partial）时完全不出 partial，预算宽裕也一样；恢复后照常发出。
TEST(ssm_budget_interval_zero)
{
    {
        SegmentStateMachine ssm = makeSsm(0, 0);
        ssm.onSpeechStart(0);
        for (int i = 1; i <= 50; ++i)
            expectNone(ssm, ms16k(i * 100), i * 1000, "interval 0 from configure: no partial");
    }

    SegmentStateMachine ssm = makeSsm(100, 0);
    ssm.onSpeechStart(0);
    expectNone(ssm, ms16k(100), 0, "arm");
    expectPartial(ssm, ms16k(100), 100, 0, 0, "partial before setLevel");
    ssm.onPartialDecoded(0, 1.0);

    ssm.setPartialIntervalMs(0);
    for (int i = 2; i <= 50; ++i)
        expectNone(ssm, ms16k(i * 100), i * 1000, "setPartialIntervalMs(0): no partial");

    ssm.setPartialIntervalMs(100);
    expectPartial(ssm, ms16k(5100), 50100, 0, 0, "partials resume after re-enabling");
}
