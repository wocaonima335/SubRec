#include "song_tracker.h"

#include "clause_rules.h"

#include <algorithm>

namespace asrhost {
namespace {
using subtitle::kAsrSamplesPerMs;
constexpr int64_t kSecond = 1000 * kAsrSamplesPerMs;
const auto spoken = [](const subtitle::Word &word) { return !isPunctuation(word.text); };
}

void SongTracker::restart(int64_t at16k)
{
    m_line = m_lastEnd = -1;
    m_listened = at16k;
}

bool SongTracker::betweenVerses(int64_t now16k) const { return m_lastEnd >= 0 && now16k - m_lastEnd < 15 * kSecond; }

bool SongTracker::due(int64_t begin16k, int64_t end16k)
{
    const bool recent = betweenVerses(end16k);
    if (end16k - begin16k < (recent ? 2 : 3) * kSecond || end16k - m_listened < (recent ? 1 : 2) * kSecond) return false;
    m_listened = end16k;
    return true;
}

bool SongTracker::hear(subtitle::FinalSegment &pass)
{
    if (spokenCount(pass.words) < (betweenVerses(pass.end16k) ? 3u : 4u)) return false;
    const auto first = std::find_if(pass.words.begin(), pass.words.end(), spoken);
    m_line = std::clamp((first->beginMs - 200) * kAsrSamplesPerMs, pass.begin16k, pass.end16k - 1);
    pass.begin16k = m_line;
    return true;
}

bool SongTracker::lineOver(const subtitle::FinalSegment &pass) const
{
    constexpr int64_t overMs = 2000;
    const auto last = std::find_if(pass.words.rbegin(), pass.words.rend(), spoken);
    return last == pass.words.rend() || pass.end16k / kAsrSamplesPerMs - last->beginMs >= overMs;
}

void SongTracker::endLine(int64_t at16k)
{
    m_line = -1;
    m_lastEnd = m_listened = at16k;
}

} // namespace asrhost
