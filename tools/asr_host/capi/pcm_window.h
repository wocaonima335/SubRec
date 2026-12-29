#pragma once
// 声音缓存：引擎还用得着的那一段连续声音（16 kHz 单声道），按录制时间轴的样本号取用。

#include "subtitle/subtitle_types.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace asrhost {

class PcmWindow {
public:
    int64_t begin() const noexcept { return m_begin; }
    int64_t end() const noexcept { return m_end; }
    const float *at(int64_t sample16k) const { return m_pcm.data() + (sample16k - m_begin); }

    void restart(int64_t at16k) // empty, and the next sound starts here
    {
        m_pcm.clear();
        m_begin = m_end = at16k;
    }
    bool fits(size_t count) const { return count <= m_pcm.max_size() - m_pcm.size(); }
    void append(const float *pcm, size_t count)
    {
        m_pcm.insert(m_pcm.end(), pcm, pcm + count);
        m_end += static_cast<int64_t>(count);
    }
    void forgetBefore(int64_t sample16k)
    {
        if (sample16k <= m_begin) return;
        m_pcm.erase(m_pcm.begin(), m_pcm.begin() + (sample16k - m_begin));
        m_begin = sample16k;
    }

    double energy(int64_t from, int64_t to) const
    {
        double sum = 0;
        for (auto i = from; i < to; ++i) {
            const double v = m_pcm[size_t(i - m_begin)];
            sum += v * v;
        }
        return sum;
    }
    // Speech without a usable mark still has to be cut somewhere: at the quietest 60 ms of its
    // last 2.5 s, which is between words more often than not.
    int64_t quietCut(int64_t from, int64_t limit) const
    {
        using subtitle::kAsrSamplesPerMs;
        constexpr int64_t window = 60 * kAsrSamplesPerMs, step = 10 * kAsrSamplesPerMs;
        auto best = limit;
        auto lowest = std::numeric_limits<double>::max();
        for (auto at = std::max(from + (limit - from) / 2, limit - 2500 * kAsrSamplesPerMs); at + window <= limit; at += step) {
            const auto sum = energy(at, at + window);
            if (sum < lowest) { lowest = sum; best = at + window / 2; }
        }
        return best;
    }

private:
    std::vector<float> m_pcm;
    int64_t m_begin = 0, m_end = 0;
};

} // namespace asrhost
