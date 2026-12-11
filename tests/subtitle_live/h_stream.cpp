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

void display_unchanged()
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
} // namespace

int main(int argc, char **argv)
{
    try {
        CHECK(argc == 2); const std::string name = argv[1];
        if (name == "revisions") revisions();
        else if (name == "display_unchanged") display_unchanged();
        else CHECK(false);
    } catch (const std::exception &e) { std::cerr << e.what() << '\n'; return 1; }
}
