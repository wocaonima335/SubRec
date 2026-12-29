#include "subtitle/live/local_agreement.h"
#include "subtitle/live/sentence_fixer.h"
#include "subtitle/live/subtitle_merger.h"
#include "subtitle/text/glossary_stage.h"
#include "subtitle/text/text_pipeline.h"

#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error( \
    std::string(__FILE__) + ":" + std::to_string(__LINE__) + ": " #expr); } while (false)

using namespace subtitle;
namespace {
struct Append final : ITextStage {
    Append(std::string suffix, bool drafts) : suffix(std::move(suffix)), drafts(drafts) {}
    bool handlesDrafts() const noexcept override { return drafts; }
    void apply(AsrResult &io) override { io.text += suffix; ++calls; }
    std::string suffix;
    bool drafts;
    int calls = 0;
};
struct Clear final : ITextStage {
    bool handlesDrafts() const noexcept override { return true; }
    void apply(AsrResult &io) override { io.text.clear(); }
};

AsrResult result(AsrResultKind kind, std::string text)
{
    AsrResult r;
    r.kind = kind;
    r.end16k = kAsrSampleRate;
    r.text = std::move(text);
    return r;
}
std::string run(const TextPipeline &pipeline, AsrResultKind kind, std::string text)
{
    auto r = result(kind, std::move(text));
    pipeline.run(r);
    return r.text;
}

void stages_run_in_order()
{
    TextPipeline pipeline;
    CHECK(run(pipeline, AsrResultKind::Final, "x") == "x");
    pipeline.add(std::make_unique<Append>("1", true));
    pipeline.add(std::make_unique<Append>("2", true));
    CHECK(run(pipeline, AsrResultKind::Final, "x") == "x12");
}

void drafts_skip_stages_for_finals()
{
    TextPipeline pipeline;
    pipeline.add(std::make_unique<Append>("1", false));
    pipeline.add(std::make_unique<Append>("2", true));
    CHECK(run(pipeline, AsrResultKind::Stream, "x") == "x2");
    CHECK(run(pipeline, AsrResultKind::Final, "x") == "x12");
}

void a_cleared_sentence_stops_there()
{
    TextPipeline pipeline;
    pipeline.add(std::make_unique<Clear>());
    const auto &after = pipeline.add(std::make_unique<Append>("1", true));
    CHECK(run(pipeline, AsrResultKind::Final, "x").empty());
    CHECK(run(pipeline, AsrResultKind::Stream, "x").empty());
    CHECK(after.calls == 0);
}

// What the header promises about dropping: no line, but the sentence counts as handled.
void a_cleared_final_is_recorded_as_dropped()
{
    TextPipeline pipeline;
    pipeline.add(std::make_unique<Clear>());
    auto r = result(AsrResultKind::Final, "观众欢呼");
    pipeline.run(r);
    SteadyClock clock;
    SubtitleDocument doc;
    SentenceFixer fixer{FixerRules{}};
    LocalAgreement agreement{2, 300};
    SubtitleMerger merger(doc, {}, fixer, agreement, clock);
    FinalSegment segment;
    segment.id = 7;
    segment.end16k = r.end16k;
    segment.text = r.text;
    merger.onFinal(segment);
    CHECK(doc.cues().empty());
    CHECK(doc.state(7) == SentenceState::Dropped);
    CHECK(doc.resumePoint16k() == r.end16k);
}

void glossary_stage_corrects_drafts_and_finals()
{
    TextPipeline pipeline;
    pipeline.add(std::make_unique<GlossaryStage>(std::vector<GlossaryEntry>{{"传中", "", true, {"船中"}}}));
    CHECK(run(pipeline, AsrResultKind::Stream, "漂亮的船中") == "漂亮的传中");
    CHECK(run(pipeline, AsrResultKind::Final, "漂亮的船中。") == "漂亮的传中。");
}

void glossary_stage_keeps_word_times()
{
    TextPipeline pipeline;
    pipeline.add(std::make_unique<GlossaryStage>(std::vector<GlossaryEntry>{{"传中", "", true, {"船中"}}}));
    auto r = result(AsrResultKind::Final, "船中好");
    const char *characters[] = {"船", "中", "好"};
    for (int i = 0; i < 3; ++i) {
        Word word;
        word.beginMs = i * 200;
        word.endMs = i * 200 + 100;
        word.text = characters[i];
        r.words.push_back(word);
    }
    pipeline.run(r);
    CHECK(r.text == "传中好");
    std::string joined;
    for (const auto &word : r.words) joined += word.text;
    CHECK(joined == r.text);
    CHECK(r.words.front().beginMs == 0);
    CHECK(r.words.back().text == "好" && r.words.back().beginMs == 400);
}

void glossary_stage_switches_while_running()
{
    TextPipeline pipeline;
    auto &glossary = pipeline.add(std::make_unique<GlossaryStage>(std::vector<GlossaryEntry>{}));
    CHECK(run(pipeline, AsrResultKind::Final, "船中") == "船中");
    glossary.setGlossary({{"传中", "", true, {"船中"}}});
    CHECK(run(pipeline, AsrResultKind::Final, "船中") == "传中");
    glossary.setGlossary({});
    CHECK(run(pipeline, AsrResultKind::Final, "船中") == "船中");
}
} // namespace

int main(int argc, char **argv)
{
    const std::pair<const char *, void (*)()> cases[] = {
        {"stages_run_in_order", stages_run_in_order},
        {"drafts_skip_stages_for_finals", drafts_skip_stages_for_finals},
        {"a_cleared_sentence_stops_there", a_cleared_sentence_stops_there},
        {"a_cleared_final_is_recorded_as_dropped", a_cleared_final_is_recorded_as_dropped},
        {"glossary_stage_corrects_drafts_and_finals", glossary_stage_corrects_drafts_and_finals},
        {"glossary_stage_keeps_word_times", glossary_stage_keeps_word_times},
        {"glossary_stage_switches_while_running", glossary_stage_switches_while_running},
    };
    if (argc != 2) return 2;
    for (const auto &test : cases) if (test.first == std::string(argv[1])) {
        try { test.second(); return 0; }
        catch (const std::exception &e) { std::cerr << e.what() << '\n'; return 1; }
    }
    std::cerr << "Unknown test: " << argv[1] << '\n';
    return 2;
}
