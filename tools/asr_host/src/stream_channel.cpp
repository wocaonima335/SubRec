#include "stream_channel.h"
#include <algorithm>
#include <chrono>
#include <stdexcept>

namespace asrhost {
StreamChannel::StreamChannel(IStreamEngine &engine, Reader reader, int64_t resume,
                             int64_t committed, Clock clock)
    : m_engine(engine), m_reader(std::move(reader)), m_clock(std::move(clock))
{
    if (resume < 0 || committed < resume) throw std::invalid_argument("invalid stream starting range");
    if (!m_clock) m_clock = [] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    begin(std::max(resume, committed - 32000));
}

void StreamChannel::begin(int64_t at)
{
    m_pos = m_begin = at;
    m_lastText.clear();
    m_decodeMs = 0;
    m_lastEmit = m_clock();
    m_engine.begin(at);
}

void StreamChannel::decode()
{
    const auto start = m_clock();
    m_engine.decodeAvailable();
    m_decodeMs += static_cast<float>(std::max<int64_t>(0, m_clock() - start));
}

void StreamChannel::emit(StreamResult r, bool endpoint, std::vector<StreamEvent> &events)
{
    if (m_cancelled.load()) return;
    m_lastText = r.text;
    m_lastEmit = m_clock();
    events.push_back({m_utt, m_begin, m_pos, std::move(r.text), std::move(r.tokens), endpoint, m_decodeMs});
    m_decodeMs = 0;
}

void StreamChannel::finishUtterance(std::vector<StreamEvent> &events)
{
    m_engine.inputFinished();
    decode();
    emit(m_engine.result(), true, events);
}

subtitle::Status StreamChannel::step(const StreamChannelInput &in, std::vector<StreamEvent> &events)
{
    if (m_done || m_cancelled.load()) return {};
    if (in.committed16k < m_pos || (in.finishing && (in.total16k < m_pos || in.total16k < 0)))
        return subtitle::Status::error(subtitle::ErrorCode::InvalidArgument, "stream watermarks moved backwards");
    if (!in.enabled) {
        if (!m_suspended) {
            if (!m_engine.result().text.empty()) finishUtterance(events);
            m_suspended = true;
        }
        if (in.finishing && m_pos >= in.total16k) m_done = true;
        return {};
    }
    if (m_suspended) {
        ++m_utt;
        begin(m_pos);
        m_suspended = false;
    }
    const auto committed = in.finishing ? std::min(in.committed16k, in.total16k) : in.committed16k;
    // 在读取前检查积压，避免一次 read 把旧音频全部追完而掩盖 >3 s 的积压。
    if (committed - m_pos > 48000) {
        ++m_utt;
        begin(committed - 8000);
        return {};
    }
    int64_t splice = -1;
    for (const auto at : in.splices)
        if (at >= m_pos && at > m_lastSplice && (splice < 0 || at < splice)) splice = at;
    const auto to = splice >= 0 ? std::min(committed, splice) : committed;
    const bool atSplice = splice >= 0 && to == splice;
    const bool atFinish = in.finishing && to == in.total16k;
    // finish 也读取不足 100 ms 的尾部，不能因最小读取粒度遗漏尾字。
    if (to - m_pos >= 1600 || atSplice || atFinish) {
        if (to > m_pos) {
            std::vector<float> pcm;
            const auto st = m_reader(m_pos, to, pcm);
            if (!st.ok()) return st;
            if (pcm.size() != static_cast<uint64_t>(to - m_pos))
                return subtitle::Status::error(subtitle::ErrorCode::SpoolReadFailed, "short stream read");
            if (m_cancelled.load()) return {};
            m_engine.accept(pcm.data(), pcm.size());
            if (m_cancelled.load()) return {};
            decode();
            m_pos = to;
        }
        if (m_cancelled.load()) return {};
        if (atFinish) {
            finishUtterance(events);
            m_done = true;
            return {};
        }
        if (atSplice || m_engine.endpoint()) {
            if (atSplice) {
                m_lastSplice = splice;
                finishUtterance(events);
            } else {
                emit(m_engine.result(), true, events);
            }
            if (m_cancelled.load()) return {};
            ++m_utt;
            begin(m_pos);
            return {};
        }
    }
    // 已读完的结果也要在定时唤醒时发送，不能等下一批 append 才解除节流。
    auto r = m_engine.result();
    const auto elapsed = m_clock() - m_lastEmit;
    // 封口不受 200 ms 节流限制；普通变化与静音保活使用同一个发送时钟。
    if ((r.text != m_lastText && elapsed >= 200) || elapsed >= 1000)
        emit(std::move(r), false, events);
    return {};
}

void StreamChannel::requestCancel() noexcept
{
    m_cancelled.store(true);
    m_engine.requestCancel();
}
} // namespace asrhost
