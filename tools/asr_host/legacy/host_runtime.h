#pragma once
// subrec-asr 运行时骨架：协议 IO、spool 尾随读取、段状态机、父进程看门（design-live-v2.md §3.3、§3.4、§7.2、§7.3、§8.2、§9.1）。
// 归属：M0 给出初版，之后归工作包 C（ZCode 终端）独占，可自由调整（不影响跨进程协议）。
//
// 线程（§9.3）
// - IO 线程：ProtocolIo 读 stdin 命令、每 1 s 发 hb、串行化全部输出；stdin EOF → 退出。
// - 解码线程：SpoolTailReader → IVad → SegmentStateMachine → IAsrEngine；发 busy / partial / final / progress。
// - 父进程看门线程：ParentWatch 等父进程句柄，返回即 TerminateProcess(GetCurrentProcess())。

#include "subtitle/legacy/asr_protocol.h"
#include "subtitle/subtitle_error.h"
#include "subtitle/subtitle_types.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace asrhost {

// ---- 协议 IO（§7.2）----
// install()：保存协议句柄（_dup(1)），再把 fd 1 指向 stderr，第三方库的 printf 都进 stderr。
// write() 线程安全（内部互斥），每条消息 encode + '\n' 后立即 flush。
class ProtocolIo {
public:
    subtitle::Status install();
    void write(const subtitle::proto::Message &);
    // 阻塞读一行；EOF 返回 nullopt；超长（> kMaxLineBytes）或非 JSON → 发 error{HostProtocolError} 后返回 nullopt。
    std::optional<subtitle::proto::Message> readCommand();
    // 上次 readCommand 返回 nullopt 是否因协议错误（区分 stdin EOF：EOF → 退出码 0）。
    bool hadProtocolError() const { return m_protocolError; }

private:
    std::mutex m_writeMutex;
    std::FILE *m_out = nullptr;
    bool m_protocolError = false;
};

// ---- spool 尾随读取（只读共享打开；以主进程 append 告知的 committed16k 为准，不信任 RIFF 长度）----
class SpoolTailReader {
public:
    subtitle::Status open(const std::string &spoolPathUtf8);
    void setCommitted(int64_t committed16k);         // IO 线程写，解码线程读（原子）
    int64_t committed() const;
    // 读 [from16k, to16k) 的 float 样本；to16k 不得超过 committed()，否则 SpoolRangeNotCommitted。
    subtitle::Status read(int64_t from16k, int64_t to16k, std::vector<float> &out);
    void close();

private:
    std::FILE *m_file = nullptr;
    uint64_t m_dataOffset = 0;        // data 块首个样本的字节偏移
    int m_bytesPerSample = 0;
    int m_sampleRate = 0;
    int m_channels = 0;
    int m_formatTag = 0;              // WAV fmt 的 audioFormat：1 = PCM16，3 = float32
    std::atomic<int64_t> m_committed{0};
};

// ---- 段状态机（§3.4、§3.5、§8.2）----
// 输入：VAD 封口事件、splice、maxSegmentMs 强切、finish；输出：何时出 partial（每 partialIntervalMs、
// 上一次未完成则跳过）、何时出 final；splice 时强制封口并丢弃该段未发出的 partial。
class SegmentStateMachine {
public:
    struct Action {
        enum Kind { None, Partial, Final } kind = None;
        subtitle::SegId id = -1;
        int64_t b16k = 0, e16k = 0;
        bool forcedCut = false;
    };
    void configure(const subtitle::LiveConfig &, int64_t resumeFrom16k, subtitle::SegId firstId);
    void onSpeechStart(int64_t at16k);
    void onSpeechEnd(int64_t at16k);                 // VAD 端点
    void onSplice(int64_t at16k);
    void onFinish(int64_t total16k);
    void setPartialIntervalMs(int ms);               // setLevel：0 = 关 partial
    // O8 partial 解码预算：partial 每次从段首重解，开销随段长增长。本段 partial 已花的解码耗时
    // 加上一次的耗时（作下一次的估计）超过 kPartialDecodeBudget × 段内已提交音频时长时，到点的
    // partial 推迟（不重排计时），音频增长后补发。final 不受影响。
    static constexpr double kPartialDecodeBudget = 0.25;
    void onPartialDecoded(subtitle::SegId id, double decodeMs);   // 解码线程在 partial 识别后调用
    Action next(int64_t committed16k, int64_t nowMs, bool partialInFlight);
    bool idle() const;                               // 无未出完的 final 且无进行中的段（finish 完成判定用）

private:
    struct Pending {
        subtitle::SegId id = -1;
        int64_t b16k = 0, e16k = 0;
        bool forcedCut = false;
    };
    int64_t m_maxSegment16k = 0;       // 0 = 不限制
    int m_partialIntervalMs = 0;
    int64_t m_pos = 0;                 // 已终结到的位置（resume 点 / 最后封口点）
    subtitle::SegId m_nextId = 0;
    bool m_open = false;
    int64_t m_segBegin = 0;
    subtitle::SegId m_segId = -1;
    int64_t m_nextPartialAtMs = -1;    // -1 = 未武装（新段的首次 next() 只武装不出 partial）
    subtitle::SegId m_lastPartialSeg = -1;
    int64_t m_lastPartialUpto = -1;
    subtitle::SegId m_budgetSeg = -1;  // O8 预算所属段；换段即清零
    double m_partialSpentMs = 0, m_partialLastMs = 0;
    std::vector<Pending> m_pending;
};

// ---- 父进程看门（§7.3）----
class ParentWatch {
public:
    // parentPid = 0 时不启动。onParentGone 在看门线程上调用，默认实现直接终止本进程。
    subtitle::Status start(int64_t parentPid, std::function<void()> onParentGone = {});
};

// 主循环：hello 握手 → 命令分发 → 解码线程管理。返回进程退出码（kExitOk 或 ErrorCode 数值）。
struct HostOptions;
int runHost(const HostOptions &);

} // namespace asrhost
