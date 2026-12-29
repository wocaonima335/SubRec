#pragma once
// 滚动草稿：定稿模型每秒约两次重读还没说完的这一句，所以草稿和定稿一样准。
// 每读一遍，由断句规则（clause_rules.h）决定开头哪部分已经可以定稿，剩下的接着当草稿；下一遍从定稿处读起，
// 这样每遍都短，长句也断在标点处而不是字中间。
// 这里只管“多久重读一次、这一遍定下什么”，读声音和排队交结果由引擎做，可以不带模型单独测试。

#include "song_tracker.h"
#include "subtitle/subtitle_types.h"

#include <cstdint>
#include <optional>

namespace asrhost {

class RollingDraft {
public:
    struct Step {
        std::optional<subtitle::FinalSegment> final; // final now; the engine numbers it
        int64_t decidedThrough = -1;                 // >= 0: everything before this is done with
        std::optional<subtitle::FinalSegment> draft; // what may still change
    };

    void restart(int64_t at16k);                     // the timeline starts again here
    void forget() { m_last = {}; }                   // the sentence was closed without a pass
    bool due(int64_t begin16k, int64_t end16k) const; // time to read the sentence again?
    Step open(subtitle::FinalSegment pass);          // the first words of a sung line
    Step next(subtitle::FinalSegment pass, SongTracker &song);

private:
    subtitle::FinalSegment m_last; // last pass over the open sentence, without what became final
    int64_t m_readThrough = 0;
};

} // namespace asrhost
