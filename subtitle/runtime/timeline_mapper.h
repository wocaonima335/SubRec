#pragma once
// 仅在 worker 线程使用。编码器的 pts 已扣除暂停，映射到成片时只记录硬边界，不再扣时。

#include <cstdint>
#include <vector>

namespace subtitle {

class ITimelineMapper {
public:
    virtual ~ITimelineMapper() = default;
    virtual void reset() noexcept = 0;
    virtual void onSplice(int64_t tap48k) = 0;
    virtual int64_t toOutput16k(int64_t tap48k) const noexcept = 0;
    virtual int64_t toOutputMs(int64_t tap48k) const noexcept = 0;
    virtual const std::vector<int64_t> &boundaries16k() const noexcept = 0;
};

class PauseTimelineMapper final : public ITimelineMapper {
public:
    void reset() noexcept override
    {
        m_boundaries16k.clear();
        m_offset48k = 0;
    }
    void onSplice(int64_t tap48k) override
    {
        const int64_t at16k = toOutput16k(tap48k);
        if (m_boundaries16k.empty() || m_boundaries16k.back() < at16k)
            m_boundaries16k.push_back(at16k);
    }
    int64_t toOutput16k(int64_t tap48k) const noexcept override { return (tap48k + m_offset48k) / 3; }
    int64_t toOutputMs(int64_t tap48k) const noexcept override { return (tap48k + m_offset48k) / 48; }
    const std::vector<int64_t> &boundaries16k() const noexcept override { return m_boundaries16k; }

private:
    std::vector<int64_t> m_boundaries16k;
    int64_t m_offset48k = 0;
};

using TimelineMapper = PauseTimelineMapper;

} // namespace subtitle
