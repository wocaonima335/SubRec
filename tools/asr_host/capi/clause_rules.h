#pragma once
// 断句规则：重读一遍当前这句之后，开头的哪一部分已经可以定稿。
// 只看两次重读的文字和每个字的时间，不碰声音、模型和引擎状态，可以单独测试（tests/asr_host/test_rolling.cpp）。
// 所有时间都在录制时间轴上；pass.end16k 就是“现在”。

#include "subtitle/subtitle_types.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace asrhost {

// SenseVoice writes punctuation as tokens of its own.
bool isPunctuation(const std::string &token);
// Words that carry text: Han characters or pieces of Latin words, not marks.
size_t spokenCount(const std::vector<subtitle::Word> &words, size_t count = SIZE_MAX);

struct ClauseCut {
    size_t words = 0;   // the first words of the pass that are final now, 0 = none yet
    int64_t atMs = -1;  // where the sound is cut: the next pass starts here
};
// previous = the pass before this one over the same sentence.
ClauseCut cutSpeech(const subtitle::FinalSegment &pass, const subtitle::FinalSegment &previous);
ClauseCut cutLyrics(const subtitle::FinalSegment &pass, const subtitle::FinalSegment &previous);

} // namespace asrhost
