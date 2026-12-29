#include "rolling_draft.h"

#include "clause_rules.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <utility>

namespace asrhost {
namespace {
using subtitle::FinalSegment;
using subtitle::kAsrSamplesPerMs;

std::string textOf(const std::vector<subtitle::Word> &words)
{
    std::string text;
    for (const auto &word : words) text += word.text;
    return text;
}

// The model closes every pass with a mark; the sentence is still being spoken.
std::optional<FinalSegment> withoutClosingMark(FinalSegment pass)
{
    while (!pass.words.empty() && isPunctuation(pass.words.back().text)) {
        const auto &mark = pass.words.back().text;
        if (pass.text.size() < mark.size() || pass.text.compare(pass.text.size() - mark.size(), mark.size(), mark)) break;
        pass.text.resize(pass.text.size() - mark.size());
        pass.words.pop_back();
    }
    if (pass.text.empty()) return std::nullopt;
    return pass;
}
}

void RollingDraft::restart(int64_t at16k)
{
    m_last = {};
    m_readThrough = at16k;
}

bool RollingDraft::due(int64_t begin16k, int64_t end16k) const
{
    constexpr int64_t firstPass = 600 * kAsrSamplesPerMs, step = 400 * kAsrSamplesPerMs;
    // Audio time between passes stays above 1.25 x the last decode, so passes never pile up.
    const auto wait = std::max(step, int64_t(m_last.decodeMs * 1.25f) * kAsrSamplesPerMs);
    return end16k - begin16k >= firstPass && end16k - m_readThrough >= wait;
}

RollingDraft::Step RollingDraft::open(FinalSegment pass)
{
    m_last = pass;
    m_readThrough = pass.end16k;
    Step step;
    step.draft = withoutClosingMark(std::move(pass));
    return step;
}

RollingDraft::Step RollingDraft::next(FinalSegment pass, SongTracker &song)
{
    m_readThrough = pass.end16k;
    Step step;
    if (song.singing() && song.lineOver(pass)) {
        step.decidedThrough = pass.end16k;
        song.endLine(pass.end16k);
        if (spokenCount(pass.words) > 1) step.final = std::move(pass);
        forget();
        return step;
    }
    if (const auto cut = song.singing() ? cutLyrics(pass, m_last) : cutSpeech(pass, m_last); cut.words) {
        const auto at = std::clamp(cut.atMs * kAsrSamplesPerMs, pass.begin16k + 1, pass.end16k - 1);
        auto clause = pass;
        clause.end16k = at;
        clause.words.resize(cut.words);
        clause.words.back().endMs = at / kAsrSamplesPerMs;
        clause.text = textOf(clause.words);
        step.final = std::move(clause);
        step.decidedThrough = at;
        pass.words.erase(pass.words.begin(), pass.words.begin() + ptrdiff_t(cut.words));
        pass.begin16k = at;
        pass.text = textOf(pass.words);
    }
    m_last = pass;
    step.draft = withoutClosingMark(std::move(pass));
    return step;
}

} // namespace asrhost
