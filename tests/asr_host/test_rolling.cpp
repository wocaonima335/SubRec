// 引擎里不带模型的几块：断句规则、听唱歌、滚动草稿、声音缓存。输入都是手写的“重读结果”。
#include "clause_rules.h"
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
