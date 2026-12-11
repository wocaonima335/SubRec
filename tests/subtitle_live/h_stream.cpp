// T14 (A8): SubtitleMerger::onStream stub. It only records the latest update and counts
// non-prefix revisions; the display (current()) and the document stay untouched until T17.
#include "h_test_support.h"

namespace {
StreamUpdate update(int64_t utt, std::string text, bool endpoint = false)
{
    StreamUpdate u; u.job = 7; u.utt = utt; u.begin16k = utt * 16000; u.upto16k = u.begin16k + 8000;
    u.text = std::move(text); u.endpoint = endpoint; return u;
}

void revisions()
{
    Rig r;
    CHECK(r.merger.streamRevisions() == 0);
    r.merger.onStream(update(0, "今"));
    r.merger.onStream(update(0, "今天"));          // prefix extension
    r.merger.onStream(update(0, "今天"));          // keep-alive, unchanged text
    CHECK(r.merger.streamRevisions() == 0);
    r.merger.onStream(update(0, "金天"));          // rewritten head
    r.merger.onStream(update(0, "金"));            // shortened
    CHECK(r.merger.streamRevisions() == 2);
    r.merger.onStream(update(0, "金天", true));
    r.merger.onStream(update(1, "明"));            // a new utt is never a revision
    CHECK(r.merger.streamRevisions() == 2);
    auto fault = update(1, ""); fault.fault = "engine exception";
    r.merger.onStream(fault);                      // a fault is not a text update
    r.merger.onStream(update(1, "明天"));
    CHECK(r.merger.streamRevisions() == 2);
    r.merger.onHostRestarted();                    // utt restarts from 0 in a new process
    r.merger.onStream(update(1, "后"));
    CHECK(r.merger.streamRevisions() == 2);
}

// T14 桩语义已被 T17 取代：保留原函数及断言供追溯，不再登记执行。
[[maybe_unused]] void t14_display_unchanged_superseded()
{
    Rig r;
    r.merger.onStream(update(0, "今天天气"));
    CHECK(!r.merger.current());
    r.merger.onPartial(partial(1));
    const auto before = r.merger.current();
    CHECK(before);
    const auto revision = r.doc.revision();
    r.merger.onStream(update(1, "完全不同的流式文本", true));
    const auto after = r.merger.current();
    CHECK(after && after->id == before->id && after->confirmedText == before->confirmedText
          && after->tentativeText == before->tentativeText);
    CHECK(r.doc.revision() == revision && r.doc.cues().empty());
}

void checkDisplay(const Rig &r, const std::string &confirmed, const std::string &tentative)
{
    const auto shown = r.merger.current();
    CHECK(shown && shown->id == -1 && shown->job == 7 && !shown->frozen);
    CHECK(shown->confirmedText == confirmed && shown->tentativeText == tentative);
}

void display_updates()
{
    Rig r;
    r.merger.onStream(update(0, "今天天气"));
    checkDisplay(r, "今天天", "气");
    r.merger.onPartial(partial(1));
    CHECK(r.merger.current()->id == 1);
    const auto revision = r.doc.revision();
    r.merger.onStream(update(1, "完全不同的流式文本", true));
    checkDisplay(r, "完全不同的流式文", "本");
    CHECK(r.doc.revision() == revision && r.doc.cues().empty());
}

void token_guard()
{
    Rig r;
    LiveConfig live; live.confirmGuardMs = 400;
    r.merger.setLiveConfig(live);
    auto u = update(0, "今天晴"); u.upto16k = 1000 * 16 + 15;
    u.tokens = {{0, 599, "今"}, {599, 600, "天"}, {600, 601, "晴"}};
    r.merger.onStream(u);
    checkDisplay(r, "今天", "晴");
    auto shown = r.merger.current();
    CHECK(shown->confirmed.size() == 2 && shown->confirmedUpto16k == 600 * 16);
    CHECK(shown->confirmed[0].text == "今" && shown->confirmed[1].endMs == 600);
    live.confirmGuardMs = 401; r.merger.setLiveConfig(live);
    r.merger.onStream(u); checkDisplay(r, "今", "天晴");
    live.confirmGuardMs = 402; r.merger.setLiveConfig(live);
    r.merger.onStream(u); checkDisplay(r, "", "今天晴");
    CHECK(r.merger.current()->confirmed.empty() && r.merger.current()->confirmedUpto16k == 0);
    live.confirmGuardMs = 0; r.merger.setLiveConfig(live);
    r.merger.onStream(u); checkDisplay(r, "今天晴", "");
    CHECK(r.merger.current()->confirmed.size() == 3 && r.merger.streamRevisions() == 0);
}

void no_tokens_utf8()
{
    Rig r;
    r.merger.onStream(update(0, "")); CHECK(!r.merger.current());
    const std::vector<std::pair<std::string, std::string>> splits = {
        {"今天", "晴"}, {"", "中"}, {"", "A"}, {"ab", "c"}, {"中文", "😀"}, {"", ""}
    };
    for (const auto &split : splits) {
        r.merger.onStream(update(0, split.first + split.second));
        checkDisplay(r, split.first, split.second);
        CHECK(r.merger.current()->confirmed.empty() && r.merger.current()->confirmedUpto16k == 0);
    }
}

void token_mismatch()
{
    Rig r;
    auto u = update(0, "今天晴");
    const std::string first = "今";
    const std::vector<std::vector<Word>> cases = {
        {{0, 100, "错误"}}, {{0, 100, "今"}}, {{0, 100, "今天晴多"}},
        {{0, 100, ""}, {100, 200, "今天晴"}},
        {{0, 100, first.substr(0, 1)}, {100, 200, first.substr(1) + "天晴"}},
        {{0, 200, "今"}, {0, 100, "天晴"}}, {{200, 100, "今天晴"}}
    };
    for (const auto &tokens : cases) {
        u.tokens = tokens; r.merger.onStream(u);
        checkDisplay(r, "今天", "晴");
        CHECK(r.merger.current()->confirmed.empty() && r.merger.current()->confirmedUpto16k == 0);
    }
    CHECK(r.merger.streamRevisions() == 0);
}

void revision_replaces()
{
    Rig r;
    r.merger.onStream(update(0, "今天"));
    r.merger.onStream(update(0, "今天天气")); checkDisplay(r, "今天天", "气");
    r.merger.onStream(update(0, "今天天气")); CHECK(r.merger.streamRevisions() == 0);
    r.merger.onStream(update(0, "金天")); checkDisplay(r, "金", "天");
    r.merger.onStream(update(0, "金")); checkDisplay(r, "", "金");
    CHECK(r.merger.streamRevisions() == 2);
    r.merger.onStream(update(1, "明天")); checkDisplay(r, "明", "天");
    auto otherJob = update(1, "后天"); otherJob.job = 8;
    r.merger.onStream(otherJob);
    CHECK(r.merger.current()->job == 8 && r.merger.current()->confirmedText == "后");
    CHECK(r.merger.streamRevisions() == 2);
}

void endpoint_retained()
{
    Rig r;
    r.merger.onStream(update(0, "今天", true));
    r.clock.advance(10000); checkDisplay(r, "今", "天");
    r.merger.onStream(update(1, ""));
    r.merger.onStream(update(1, "", true));
    checkDisplay(r, "今", "天");
    r.clock.advance(10000); checkDisplay(r, "今", "天");
    r.merger.onStream(update(2, "明天")); checkDisplay(r, "明", "天");
}

void overlap_final_takes_over()
{
    // endpoint 与尚未结束的当前句都可被重叠终稿接管；下一句空保活不改变显示句身份。
    for (bool endpoint : {false, true}) {
        Rig r;
        r.merger.onStream(update(0, "今天", endpoint));
        r.merger.onStream(update(1, ""));
        r.clock.advance(10000);
        r.merger.onFinal(final(1, 200, 800, "今天天晴。"));
        auto shown = r.merger.current();
        CHECK(shown && shown->id == 1 && shown->confirmedText == "今天天晴。" && shown->tentativeText.empty());
        CHECK(r.doc.resumePoint16k() == 800 * 16 && !r.doc.cues().empty());
        r.clock.advance(2999); CHECK(r.merger.current());
        r.clock.advance(1); CHECK(!r.merger.current());
    }
}

void old_final_no_reclaim()
{
    Rig r;
    r.merger.onStream(update(0, "今天", true));
    r.merger.onStream(update(1, "明天"));
    r.merger.onFinal(final(100, 0, 1000, "今天天晴。"));
    checkDisplay(r, "明", "天");
    CHECK(r.doc.resumePoint16k() == 16000 && !r.doc.cues().empty());
    r.clock.advance(3001); checkDisplay(r, "明", "天");
    r.merger.onFinal(final(101, 1000, 1600, "明天下雨。"));
    CHECK(r.merger.current()->id == 101);
}

void nonoverlap_final_keeps_stream()
{
    // 两端相接不算重叠；空流式区间也不能触发接管。
    for (const auto &interval : std::vector<std::pair<int64_t, int64_t>>{{0, 1000}, {1500, 2000}, {2000, 3000}}) {
        Rig r;
        r.merger.onStream(update(1, "明天", true));
        r.merger.onFinal(final(1, interval.first, interval.second));
        checkDisplay(r, "明", "天");
        CHECK(!r.doc.cues().empty());
    }
    Rig r;
    auto u = update(1, "明天", true); u.upto16k = u.begin16k;
    r.merger.onStream(u);
    r.merger.onFinal(final(1, 0, 2000)); checkDisplay(r, "明", "天");
    Rig other;
    other.merger.onStream(update(0, "今天", true));
    auto f = final(1, 0, 1000); f.job = 8;
    other.merger.onFinal(f); checkDisplay(other, "今", "天");
}

void final_discards_draft()
{
    Rig r;
    r.merger.onStream(update(0, "今天", true));
    r.merger.onFinal(final(1, 0, 1000));
    r.clock.advance(2000);
    r.merger.onStream(update(0, "今天晴", true));
    CHECK(r.merger.current()->id == 1);
    r.clock.advance(1000); CHECK(!r.merger.current());
    r.merger.onStream(update(0, "今天晴", true)); CHECK(!r.merger.current());
    r.merger.onStream(update(1, "明天")); checkDisplay(r, "明", "天");
    r.merger.onStream(update(0, "今天晴", true)); checkDisplay(r, "明", "天");
}

void clear_boundaries()
{
    for (bool splice : {false, true}) {
        Rig r;
        r.merger.onStream(update(0, "今天", true));
        r.merger.onStream(update(0, "金天", true));
        CHECK(r.merger.streamRevisions() == 1);
        if (splice) r.merger.onSplice(8000); else r.merger.onHostRestarted();
        CHECK(!r.merger.current());
        CHECK(r.doc.hardBoundaries16k().size() == (splice ? 1u : 0u));
        r.merger.onStream(update(0, "明天")); checkDisplay(r, "明", "天");
        CHECK(r.merger.streamRevisions() == 1);
    }
}

void clear_levels()
{
    for (auto level : {DegradeLevel::L1FinalOnly, DegradeLevel::L2CatchUp, DegradeLevel::L3Deferred, DegradeLevel::L4Failed}) {
        Rig r;
        r.merger.onStream(update(0, "今天", true));
        r.merger.onLevelChanged(level); CHECK(!r.merger.current());
        r.merger.onStream(update(1, "明天")); CHECK(!r.merger.current());
        r.merger.onFinal(final(1, 0, 1000));
        CHECK(bool(r.merger.current()) == (level == DegradeLevel::L1FinalOnly));
        r.merger.onLevelChanged(DegradeLevel::L0Live);
        r.merger.onStream(update(2, "后天")); checkDisplay(r, "后", "天");
    }
}

void fault_ignored()
{
    Rig r;
    auto fault = update(0, "今天"); fault.fault = "engine exception";
    r.merger.onStream(fault); CHECK(!r.merger.current());
    r.merger.onStream(update(0, "今天", true));
    fault = update(1, "错误", true); fault.fault = "engine exception";
    r.merger.onStream(fault); checkDisplay(r, "今", "天");
    fault.utt = 0; r.merger.onStream(fault); checkDisplay(r, "今", "天");
    CHECK(r.merger.streamRevisions() == 0);
    r.merger.onFinal(final(1, 0, 1000)); CHECK(r.merger.current()->id == 1);
}

void isolated_from_document()
{
    Rig r;
    LiveConfig live; live.writeConfirmedToPart = true; live.provisionalMinSegmentMs = 0;
    r.merger.setLiveConfig(live);
    auto u = update(0, "今天。晴"); u.upto16k = 64000;
    u.tokens = {{0, 1000, "今"}, {1000, 2000, "天。"}, {2000, 3900, "晴"}};
    r.merger.onStream(u); r.merger.onStream(u);
    checkDisplay(r, "今天。", "晴");
    CHECK(r.agreement.stats().pushes == 0 && r.agreement.state().id == -1);
    CHECK(r.agreement.state().confirmedText.empty() && r.agreement.state().tentativeText.empty());
    CHECK(r.doc.revision() == 0 && r.doc.cues().empty() && r.doc.segmentsForSidecar().empty());
    CHECK(r.doc.resumePoint16k() == 0 && !r.merger.shouldFlushPart(20000));
    Temp tmp("stream-isolated");
    const auto path = tmp.dir / "stream.srt.part";
    CHECK(r.merger.flushPart(path, {}).ok() && parse(path).empty());
}
} // namespace

int main(int argc, char **argv)
{
    try {
        CHECK(argc == 2); const std::string name = argv[1];
        if (name == "revisions") revisions();
        else if (name == "display_updates") display_updates();
        else if (name == "token_guard") token_guard();
        else if (name == "no_tokens_utf8") no_tokens_utf8();
        else if (name == "token_mismatch") token_mismatch();
        else if (name == "revision_replaces") revision_replaces();
        else if (name == "endpoint_retained") endpoint_retained();
        else if (name == "overlap_final_takes_over") overlap_final_takes_over();
        else if (name == "old_final_no_reclaim") old_final_no_reclaim();
        else if (name == "nonoverlap_final_keeps_stream") nonoverlap_final_keeps_stream();
        else if (name == "final_discards_draft") final_discards_draft();
        else if (name == "clear_boundaries") clear_boundaries();
        else if (name == "clear_levels") clear_levels();
        else if (name == "fault_ignored") fault_ignored();
        else if (name == "isolated_from_document") isolated_from_document();
        else CHECK(false);
    } catch (const std::exception &e) { std::cerr << e.what() << '\n'; return 1; }
}
