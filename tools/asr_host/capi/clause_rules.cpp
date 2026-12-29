#include "clause_rules.h"

#include <algorithm>
#include <cstdlib>

namespace asrhost {
namespace {
using subtitle::FinalSegment;
using subtitle::Word;

constexpr int64_t kMinClauseMs = 1500;
constexpr size_t kSongLineChars = 6; // a sung line this long may end at a mark or a short rest

int64_t beginMs(const FinalSegment &pass) { return pass.begin16k / subtitle::kAsrSamplesPerMs; }
int64_t nowMs(const FinalSegment &pass) { return pass.end16k / subtitle::kAsrSamplesPerMs; }

// A place where a sentence may be cut. The point of "1.94" and the comma of "1,000" are not.
bool isClauseMark(const std::vector<Word> &words, size_t i)
{
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    if (!isPunctuation(words[i].text)) return false;
    return !(words[i].text.size() == 1 && i && i + 1 < words.size() && !words[i - 1].text.empty() &&
             !words[i + 1].text.empty() && digit(words[i - 1].text.back()) && digit(words[i + 1].text.front()));
}

// Both passes read the same sentence, and the words account for all of its text.
bool comparable(const FinalSegment &pass, const FinalSegment &previous)
{
    std::string joined;
    for (const auto &word : pass.words) joined += word.text;
    return joined == pass.text && previous.begin16k == pass.begin16k;
}

// A clause that two passes agree on and that ended over a second ago is final. Every pass costs
// more the longer the sentence is, so after 5 s it is enough that both passes put a mark at the
// same place, whatever they made of the words, and after 7 s the mark of one pass will do.
ClauseCut cutAtMark(const FinalSegment &pass, const FinalSegment &previous, size_t minChars)
{
    constexpr int64_t settledMs = 1000, longMs = 5000, longSettledMs = 700;
    constexpr int64_t urgentMs = 7000, urgentSettledMs = 500, samePlaceMs = 300;
    const auto from = beginMs(pass), now = nowMs(pass);
    const auto endsClause = [&](size_t i) {
        return isClauseMark(pass.words, i) && pass.words[i].endMs - from >= kMinClauseMs &&
               (!minChars || spokenCount(pass.words, i) >= minChars);
    };
    const auto samePlace = [&](const Word &mark) {
        for (size_t i = 0; i < previous.words.size(); ++i)
            if (isClauseMark(previous.words, i) &&
                std::abs(previous.words[i].beginMs - mark.beginMs) <= samePlaceMs) return true;
        return false;
    };
    size_t settled = 0;
    const auto count = std::min(pass.words.size(), previous.words.size());
    for (size_t i = 0; i + 1 < count && pass.words[i].text == previous.words[i].text; ++i)
        if (endsClause(i) && pass.words[i].endMs + settledMs <= now) settled = i + 1;
    const bool urgent = now - from >= urgentMs;
    if (!settled && now - from >= longMs)
        for (size_t i = 0; i + 1 < pass.words.size(); ++i)
            if (endsClause(i) && pass.words[i].endMs + (urgent ? urgentSettledMs : longSettledMs) <= now &&
                (urgent || samePlace(pass.words[i])))
                settled = i + 1;
    if (!settled) return {};
    // Token times are spikes inside the sounds: cut half way between the mark and the next word.
    const auto &mark = pass.words[settled - 1];
    return {settled, (mark.beginMs + mark.endMs) / 2};
}

// How long a rest has to be to end a sung line before words[count]. Slow songs rest inside
// their lines, for longer than fast ones do between them: a line of a few characters waits
// for a long rest, a longer one for a rest that stands out from its own pace.
int64_t lineRestMs(const std::vector<Word> &words, size_t count)
{
    constexpr int64_t restMs = 900, shortLineRestMs = 1800;
    std::vector<int64_t> gaps;
    int64_t previous = -1;
    for (size_t i = 0; i < count; ++i) {
        if (isPunctuation(words[i].text)) continue;
        if (previous >= 0) gaps.push_back(words[i].beginMs - previous);
        previous = words[i].beginMs;
    }
    if (gaps.size() + 1 < kSongLineChars) return shortLineRestMs;
    std::nth_element(gaps.begin(), gaps.begin() + ptrdiff_t(gaps.size() / 2), gaps.end());
    return std::max(restMs, 2 * gaps[gaps.size() / 2]);
}

// Sung lines end at a rest, mostly without a mark: at the longest one that is long enough.
ClauseCut cutAtRest(const FinalSegment &pass, const FinalSegment &previous)
{
    constexpr int64_t urgentMs = 9000;
    const auto from = beginMs(pass);
    const bool tooLong = nowMs(pass) - from >= urgentMs;
    const auto count = std::min(pass.words.size(), previous.words.size());
    ClauseCut cut;
    int64_t longest = 0;
    size_t before = pass.words.size();
    for (size_t i = 0; i < pass.words.size(); ++i) {
        if (!tooLong && (i >= count || pass.words[i].text != previous.words[i].text)) break;
        if (isPunctuation(pass.words[i].text)) continue;
        if (before < i && pass.words[i].beginMs - from >= kMinClauseMs) {
            const auto rest = pass.words[i].beginMs - pass.words[before].beginMs;
            if (rest > longest && (tooLong || rest >= lineRestMs(pass.words, i))) {
                longest = rest;
                cut = {i, pass.words[i].beginMs - std::min<int64_t>(100, rest / 2)};
            }
        }
        before = i;
    }
    return cut;
}
} // namespace

bool isPunctuation(const std::string &token)
{
    for (const char *mark : {"，", "。", "？", "！", "、", "；", "：", ",", ".", "?", "!"})
        if (token == mark) return true;
    return false;
}

size_t spokenCount(const std::vector<Word> &words, size_t count)
{
    return size_t(std::count_if(words.begin(), words.begin() + ptrdiff_t(std::min(count, words.size())),
                                [](const auto &w) { return !isPunctuation(w.text); }));
}

ClauseCut cutSpeech(const FinalSegment &pass, const FinalSegment &previous)
{
    return comparable(pass, previous) ? cutAtMark(pass, previous, 0) : ClauseCut{};
}

// Lyrics are shown line by line, and the model likes a mark after the first two or three words
// of a line ("在我眼中，你是谁"): that one does not end a sung line.
ClauseCut cutLyrics(const FinalSegment &pass, const FinalSegment &previous)
{
    if (!comparable(pass, previous)) return {};
    const auto cut = cutAtMark(pass, previous, kSongLineChars);
    return cut.words ? cut : cutAtRest(pass, previous);
}

} // namespace asrhost
