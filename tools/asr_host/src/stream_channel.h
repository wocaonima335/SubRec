#pragma once
// T15 的纯逻辑驱动器：不持有线程、spool 或协议对象。
#include "asr_engine.h"
#include <atomic>
#include <functional>

namespace asrhost {
struct StreamEvent {
    int64_t utt = 0, b16k = 0, upto16k = 0;
    std::string text;
    std::vector<subtitle::Word> tokens;
    bool endpoint = false;
    float decodeMs = 0; // 自上一条事件以来的解码墙钟时间。
};

struct StreamChannelInput {
    int64_t committed16k = 0;
    std::vector<int64_t> splices; // 已知 splice 的绝对位置，可保留已消费项。
    bool enabled = true; // T16 将 pause 或 partialIntervalMs==0 映射成 false。
    bool finishing = false;
    int64_t total16k = 0;
};

class StreamChannel {
public:
    using Clock = std::function<int64_t()>; // 单调毫秒时钟。
    using Reader = std::function<subtitle::Status(int64_t, int64_t, std::vector<float> &)>;
    // 引擎须已 load；其生命期覆盖驱动器。每次 open 创建一个驱动器，utt 从 0 起。
    StreamChannel(IStreamEngine &, Reader, int64_t resumeFrom16k, int64_t committed16k,
                  Clock clock = {});
    // T16 在工作线程每次唤醒后传入水位快照；事件由调用方转成协议消息。
    // Reader 必须精确返回 [begin,end)；错误/异常由 T16 转成流式通道故障。
    subtitle::Status step(const StreamChannelInput &, std::vector<StreamEvent> &events);
    void requestCancel() noexcept; // 可在 IO 线程调用；解除 fake 挂起，不再发事件。
    int64_t position16k() const { return m_pos; }
    int64_t begin16k() const { return m_begin; } // 故障消息仍携带当前句的起点。
    int64_t utterance() const { return m_utt; }
    bool done() const { return m_done; }
private:
    void begin(int64_t);
    void decode();
    void emit(StreamResult, bool, std::vector<StreamEvent> &);
    void finishUtterance(std::vector<StreamEvent> &);
    IStreamEngine &m_engine;
    Reader m_reader;
    Clock m_clock;
    std::atomic<bool> m_cancelled{false};
    int64_t m_pos = 0, m_begin = 0, m_utt = 0, m_lastEmit = 0, m_lastSplice = -1;
    std::string m_lastText;
    float m_decodeMs = 0;
    bool m_suspended = false, m_done = false;
};
} // namespace asrhost
