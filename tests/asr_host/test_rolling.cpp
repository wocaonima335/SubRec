// 引擎里不带模型的几块：断句规则、听唱歌、滚动草稿、声音缓存。输入都是手写的“重读结果”。
#include "clause_rules.h"
#include "pcm_window.h"
#include "rolling_draft.h"
#include "song_tracker.h"
#include "test_framework.h"

#include <string>
#include <utility>
#include <vector>

using namespace asrhost;
using subtitle::FinalSegment;

namespace {
constexpr int64_t kMs = subtitle::kAsrSamplesPerMs;

// One token per character, each `stepMs` after the last; "_" is a rest of one step.
FinalSegment pass(const std::string &text, int64_t beginMs, int64_t endMs, int64_t stepMs = 250)
{
    FinalSegment result;
    result.begin16k = beginMs * kMs;
    result.end16k = endMs * kMs;
    int64_t at = beginMs;
    for (size_t i = 0; i < text.size();) {
        const auto start = i++;
        while (i < text.size() && (static_cast<unsigned char>(text[i]) & 0xc0) == 0x80) ++i;
        const auto token = text.substr(start, i - start);
        if (token != "_") {
            subtitle::Word word;
            word.beginMs = at;
            word.endMs = at + stepMs;
            word.text = token;
            result.words.push_back(word);
            result.text += token;
        }
        at += stepMs;
    }
    return result;
}
std::string firstWords(const FinalSegment &from, size_t count)
{
    std::string text;
    for (size_t i = 0; i < count; ++i) text += from.words[i].text;
    return text;
}
} // namespace

TEST(rules_speech_is_final_once_two_passes_agree)
{
    const auto before = pass("一二三四五六七，八九", 1000, 3600);
    const auto now = pass("一二三四五六七，八九十一", 1000, 4100);
    const auto cut = cutSpeech(now, before);
    CHECK(firstWords(now, cut.words) == "一二三四五六七，");
    CHECK(cut.atMs == 1000 + 7 * 250 + 125); // the middle of the mark
    CHECK(!cutSpeech(now, {}).words);        // one pass alone settles nothing
    CHECK(!cutSpeech(now, pass("一二三四无六七，八九", 1000, 3600)).words);
    CHECK(!cutSpeech(now, pass("一二三四五六七，八九", 900, 3600)).words); // another sentence
    CHECK(!cutSpeech(pass("一二三四五六七，八九", 1000, 3600), before).words); // the mark is too fresh
}

TEST(rules_speech_ignores_short_clauses_and_numbers)
{
    const auto brief = pass("一二，三四五六七八九十", 0, 3000);
    CHECK(!cutSpeech(brief, brief).words);
    const auto number = pass("身高有一米1.94呢好的好的", 0, 4000);
    CHECK(!cutSpeech(number, number).words);
}

TEST(rules_long_speech_settles_for_less)
{
    // The words differ, the comma is at the same place.
    const auto a = pass("一二三四五六七八，九十一二三四五六七八", 0, 5200);
    const auto b = pass("甲乙丙丁戊己庚辛，壬癸子丑寅卯辰巳午未", 0, 5200);
    CHECK(firstWords(a, cutSpeech(a, b).words) == "一二三四五六七八，");
    const auto elsewhere = pass("甲乙丙丁戊己庚辛壬癸，子丑寅卯辰巳午未", 0, 5200);
    CHECK(!cutSpeech(a, elsewhere).words);
    auto late = a; // after 7 s one pass is enough
    late.end16k = 7000 * kMs;
    CHECK(cutSpeech(late, elsewhere).words == 9);
}

TEST(rules_need_words_that_match_the_text)
{
    auto now = pass("一二三四五六七，八九十一", 0, 3500);
    const auto before = now;
    now.text += "二";
    CHECK(!cutSpeech(now, before).words && !cutLyrics(now, before).words);
}

TEST(rules_lyrics_keep_an_early_mark_inside_the_line)
{
    const auto early = pass("在我眼中，你是谁呀", 0, 4000, 400); // speech would end there
    CHECK(cutSpeech(early, early).words == 5);
    CHECK(!cutLyrics(early, early).words);
    const auto whole = pass("在我眼中，你是谁，_____", 0, 5000, 400);
    auto next = pass("在我眼中，你是谁，风", 0, 5000, 400);
    CHECK(firstWords(next, cutLyrics(next, next).words) == "在我眼中，你是谁，");
    CHECK(!cutLyrics(whole, whole).words); // nothing follows the mark yet
}

TEST(rules_lyrics_end_at_a_rest)
{
    const auto line = pass("一二三四五六____七八", 0, 3200);
    const auto cut = cutLyrics(line, line);
    CHECK(firstWords(line, cut.words) == "一二三四五六");
    CHECK(cut.atMs == 10 * 250 - 100); // just before the next word
    CHECK(!cutSpeech(line, line).words);
    const auto brief = pass("一二三____四五六", 0, 3000); // a short line waits for a longer rest
    CHECK(!cutLyrics(brief, brief).words);
    const auto paused = pass("一二三________四五六", 0, 4000);
    CHECK(firstWords(paused, cutLyrics(paused, paused).words) == "一二三");
}

TEST(song_listens_now_and_then)
{
    constexpr int64_t second = 1000 * kMs;
    SongTracker song;
    song.restart(10 * second);
    CHECK(!song.due(10 * second, 12 * second)); // too little to go by
    CHECK(song.due(10 * second, 13 * second));
    CHECK(!song.due(10 * second, 14 * second)); // it has just listened
    CHECK(song.due(10 * second, 15 * second));
    song.endLine(20 * second); // between two verses it listens sooner and more often
    CHECK(song.due(20 * second, 22 * second));
    CHECK(song.due(20 * second, 23 * second));
    CHECK(!song.due(34 * second, 36 * second)); // 15 s later it is just music again
}

TEST(song_starts_with_a_few_words)
{
    SongTracker song;
    song.restart(0);
    auto hum = pass("，啦啦啦", 1000, 5000);
    CHECK(!song.hear(hum) && !song.singing()); // the model makes a word or two of pure music
    auto words = pass("，你是谁呀", 1000, 5000);
    CHECK(song.hear(words) && song.singing());
    CHECK(song.lineBegin() == (1000 + 250 - 200) * kMs && words.begin16k == song.lineBegin());
    song.endLine(6000 * kMs);
    auto next = pass("啦啦啦", 6000, 9000); // after a line three are enough
    CHECK(song.hear(next) && song.lineBegin() == 6000 * kMs);
    song.drop();
    CHECK(!song.singing());
}

TEST(song_line_ends_when_the_voice_stops)
{
    SongTracker song;
    song.restart(0);
    auto line = pass("你是谁呀", 0, 2700);
    CHECK(song.hear(line));
    CHECK(!song.lineOver(line)); // the last word began at 750 ms
    line.end16k = 2750 * kMs;
    CHECK(song.lineOver(line));
    CHECK(song.lineOver(pass("。", 0, 1000))); // nothing left but a mark
}

TEST(draft_goes_on_where_the_final_ended)
{
    RollingDraft draft;
    SongTracker song;
    draft.restart(0);
    song.restart(0);
    auto step = draft.next(pass("一二三四五六七，八九", 0, 2800), song);
    CHECK(!step.final && step.decidedThrough < 0 && step.draft->text == "一二三四五六七，八九");
    step = draft.next(pass("一二三四五六七，八九十一", 0, 3200), song);
    CHECK(step.final && step.final->text == "一二三四五六七，");
    CHECK(step.decidedThrough == 1875 * kMs && step.final->end16k == step.decidedThrough);
    CHECK(step.final->words.back().endMs == 1875);
    CHECK(step.draft && step.draft->text == "八九十一" && step.draft->begin16k == step.decidedThrough);
}

TEST(draft_has_no_closing_mark)
{
    RollingDraft draft;
    SongTracker song;
    auto step = draft.next(pass("你好吗？", 0, 1000), song);
    CHECK(step.draft->text == "你好吗" && step.draft->words.size() == 3);
    step = draft.next(pass("。", 0, 1400), song);
    CHECK(!step.draft && !step.final);
}

TEST(draft_waits_for_a_slow_recogniser)
{
    RollingDraft draft;
    SongTracker song;
    draft.restart(0);
    CHECK(!draft.due(0, 500 * kMs) && draft.due(0, 600 * kMs));
    draft.next(pass("一二", 0, 600), song);
    CHECK(!draft.due(0, 900 * kMs) && draft.due(0, 1000 * kMs));
    auto slow = pass("一二三", 0, 1000);
    slow.decodeMs = 800;
    draft.next(slow, song);
    CHECK(!draft.due(0, 1900 * kMs) && draft.due(0, 2000 * kMs));
    draft.forget(); // the sentence closed: the next one does not wait for it
    CHECK(draft.due(1000 * kMs, 1600 * kMs));
}

TEST(draft_finishes_a_sung_line)
{
    RollingDraft draft;
    SongTracker song;
    song.restart(0);
    auto heard = pass("你是谁呀", 0, 3000, 500);
    CHECK(song.hear(heard));
    CHECK(draft.open(heard).draft->text == "你是谁呀");
    auto step = draft.next(pass("你是谁呀", 0, 3600, 500), song);
    CHECK(step.final && step.final->text == "你是谁呀" && !step.draft);
    CHECK(step.decidedThrough == 3600 * kMs && !song.singing());
    auto again = pass("啦啦啦", 3600, 5000, 100);
    CHECK(song.hear(again));
    step = draft.next(pass("啦", 3600, 6000), song); // one character is not a line
    CHECK(!step.final && !step.draft && step.decidedThrough == 6000 * kMs);
}

TEST(pcm_window_keeps_the_timeline)
{
    PcmWindow pcm;
    pcm.restart(1000);
    const std::vector<float> block{1.f, 2.f, 3.f, 4.f};
    pcm.append(block.data(), block.size());
    pcm.append(block.data(), block.size());
    CHECK(pcm.begin() == 1000 && pcm.end() == 1008 && *pcm.at(1005) == 2.f);
    pcm.forgetBefore(1003);
    CHECK(pcm.begin() == 1003 && pcm.end() == 1008 && *pcm.at(1003) == 4.f && *pcm.at(1005) == 2.f);
    pcm.forgetBefore(900);
    CHECK(pcm.begin() == 1003);
    CHECK(pcm.energy(1004, 1006) == 5.);
    pcm.restart(2000);
    CHECK(pcm.begin() == 2000 && pcm.end() == 2000);
}

TEST(pcm_window_cuts_at_the_quietest_place)
{
    PcmWindow pcm;
    pcm.restart(0);
    std::vector<float> sound(size_t(10000 * kMs), 0.5f);
    for (int64_t i = 8000 * kMs; i < 8060 * kMs; ++i) sound[size_t(i)] = 0.f;
    for (int64_t i = 2000 * kMs; i < 2100 * kMs; ++i) sound[size_t(i)] = 0.f; // too early to count
    pcm.append(sound.data(), sound.size());
    CHECK(pcm.quietCut(0, pcm.end()) == 8030 * kMs);
}
