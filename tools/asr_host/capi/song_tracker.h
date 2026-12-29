#pragma once
// 听唱歌：人声检测（Silero）把伴奏上的歌声当成没有人说话，任何阈值都一样；识别模型却读得出歌词，
// 而对没有人声的音乐只读出零星一两个字。所以在检测器听不到人声、声音又不小的时候，让模型试读最近几秒，
// 读出几个字就开始一句歌词，直到歌声停下 2 秒。
// 这里只管“什么时候试听、一句从哪开始、什么时候唱完”，读声音由引擎做。时间都是 16 kHz 样本号。

#include "subtitle/subtitle_types.h"

#include <cstdint>

namespace asrhost {

class SongTracker {
public:
    static constexpr int64_t kWindow = 5000 * subtitle::kAsrSamplesPerMs; // it listens to the last 5 s

    void restart(int64_t at16k);                    // the timeline starts again here
    bool singing() const noexcept { return m_line >= 0; }
    int64_t lineBegin() const noexcept { return m_line; }

    // Is it time to listen to [begin16k, end16k)? A yes counts as having listened.
    bool due(int64_t begin16k, int64_t end16k);
    // What the recogniser made of it. True: somebody sings, and pass now begins with the line.
    bool hear(subtitle::FinalSegment &pass);
    bool lineOver(const subtitle::FinalSegment &pass) const; // the voice has stopped
    void endLine(int64_t at16k);
    void drop() noexcept { m_line = -1; }           // the recording ends inside a line

private:
    bool betweenVerses(int64_t now16k) const;
    int64_t m_line = -1;        // begin of the open sung line, -1 = none
    int64_t m_lastEnd = -1;     // where the last one ended
    int64_t m_listened = 0;     // end of the sound it last listened to
};

} // namespace asrhost
