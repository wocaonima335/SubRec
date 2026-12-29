// subrec-asr 运行时（工作包 C，design-live-v2.md §9.1 右侧框）。
//
// 线程
// - IO（main）：ProtocolIo 读命令、命令分发、load；stdin EOF / 协议错误 → 退出。
// - 心跳：每 kHeartbeatIntervalMs 发 hb{seq, state, rssMB}；fakeHangAllActive 置位后停发（§11.1 hangAll）。
// - 解码：SpoolTailReader 尾随 spool → 能量 VAD → SegmentStateMachine → IAsrEngine；
//   每次解码前发 busy，final 后发 progress；静音（无开段、无待出 final）时按 ≥1 s 限频发
//   静音水位 progress；finish 全部 final 发完 → done。
// - 流式：独立 reader#2 → StreamChannel → IStreamEngine，仅发 stream；故障回落基线 partial。
// - 父看门：ParentWatch（独立实现文件）。
//
// 命令路由：append 只推进 committed（原子）；splice/setLevel/pause/resume/finish/cancel 入共享队列，
// 由解码线程在下一个循环应用。role=refine 的实例只接受 hello/load/refine/cancel/quit（acceptedByRole）。

#include "host_runtime.h"

#include "asr_engine.h"
#include "engine_fake.h"
#include "fake_hooks.h"
#include "host_options.h"
#include "stream_channel.h"

#include "subtitle/legacy/asr_protocol.h"
#include "subtitle/subtitle_error.h"
#include "subtitle/subtitle_types.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#include <psapi.h>
#else
#include <cstdlib>
#endif

#ifndef SUBREC_ASR_VERSION
#define SUBREC_ASR_VERSION "0.0.0-dev"
#endif

namespace asrhost {

namespace {

constexpr int64_t kStreamSummaryPeriodMs = 5000;

enum HostState { kStateIdle = 0, kStateLoading = 1, kStateDecoding = 2, kStatePaused = 3 };

int64_t nowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

int currentRssMb()
{
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS pm{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pm, sizeof pm))
        return static_cast<int>(pm.WorkingSetSize / (1024 * 1024));
    return 0;
#elif defined(__linux__)
    std::FILE *f = std::fopen("/proc/self/status", "r");
    if (!f)
        return 0;
    char line[256];
    int rss = 0;
    while (std::fgets(line, sizeof line, f)) {
        if (std::sscanf(line, "VmRSS: %d kB", &rss) == 1)
            break;
    }
    std::fclose(f);
    return rss / 1024;
#else
    return 0;
#endif
}

// 复用 --fake / load.fakeOptions；只在请求流式时按 stream 前缀拆分，旧路径原样保留。
std::pair<std::string, std::string> splitStreamOptions(const std::string &options)
{
    std::pair<std::string, std::string> out;
    std::istringstream input(options);
    std::string item;
    while (std::getline(input, item, ',')) {
        auto &dest = item.compare(0, 6, "stream") == 0 ? out.second : out.first;
        if (!dest.empty()) dest += ',';
        dest += item;
    }
    return out;
}

const char *streamLoadReason(subtitle::ErrorCode code)
{
    using subtitle::ErrorCode;
    switch (code) {
    case ErrorCode::EngineUnknown:
    case ErrorCode::NotSupported:
    case ErrorCode::EngineRuntimeMissing:
    case ErrorCode::EngineSymbolMissing: return "engine";
    case ErrorCode::ModelNotInstalled:
    case ErrorCode::ModelInstalledStale: return "missing";
    case ErrorCode::OutOfMemory:
    case ErrorCode::GpuOutOfMemory: return "oom";
    default: return "load";
    }
}

// 假引擎可能携带 illegalInstr（启动即退出）；--fake 与 load.fakeOptions 两处入口都检查。
bool fakeOptionsRequestIllegalInstr(const HostOptions &opt)
{
    if (opt.engine != "fake" || !fakeEngineAllowed() || opt.fakeOptions.empty())
        return false;
    FakeEngineOptions fo;
    subtitle::Status st;
    return parseFakeOptions(opt.fakeOptions, fo, &st) && fo.illegalInstr;
}

class HostRuntime {
public:
    explicit HostRuntime(const HostOptions &opt) : m_opt(opt) {}

    int run();

private:
    struct JobInfo {
        subtitle::JobId id = 0;
        bool live = true;
        int64_t resumeFrom16k = 0;
        int64_t committed16k = 0;
        std::string streamLoadFault;
        std::string spoolPath;
    };

    // IO 线程写、解码线程读的控制面。
    struct Shared {
        std::mutex mu;
        std::condition_variable cv;
        struct Cmd {
            enum Kind { Splice, SetPartial } kind;
            int64_t a = 0;
        };
        std::vector<Cmd> cmds;
        bool paused = false;
        uint64_t pauseRevision = 0;
        bool cancelled = false;
        bool finishing = false;
        int64_t finishTotal = 0;
        bool stop = false;
        // 流式控制面与 SSM 队列分离，不能由任一消费者抢走另一通道的命令。
        bool streamActive = false, streamFailed = false, streamFaultPending = false;
        int lastPartialIntervalMs = 0;
        uint64_t streamRevision = 0;
        std::vector<int64_t> streamSplices;
    };

    void handleLoad(const subtitle::proto::Load &ld);
    void handleOpen(const subtitle::proto::Open &op);
    void handleRefine(const subtitle::proto::Refine &rf);
    void startHeartbeat();
    void stopHeartbeat();
    void startDecodeLive(JobInfo job);
    void startDecodeRefine(subtitle::proto::Refine rf);
    void stopDecodeThread();
    void decodeLoopLive(JobInfo job);
    void streamLoopLive(JobInfo job);
    std::string loadStreamEngine();
    void decodeLoopRefine(subtitle::proto::Refine rf);
    void sendError(subtitle::JobId job, subtitle::Status st);
    template <typename... T> void diag(subtitle::JobId job, const T &...fields) {
        try {
            std::ostringstream line;
            line << "[SubDiag:host] monoMs=" << nowMs() << " job=" << job << ' ';
            (line << ... << fields);
            m_io.write(subtitle::proto::Log{"info", line.str()});
        } catch (...) {} // Diagnostic allocation must not abort a job.
    }
    void setState(int s) { m_state.store(s, std::memory_order_relaxed); }

    HostOptions m_opt;
    ProtocolIo m_io;
    bool m_ioProtocolError = false;

    std::unique_ptr<IAsrEngine> m_engine;
    // 引擎只在流式线程使用；IO 仅在 join 后替换，并可随时 requestCancel。
    std::unique_ptr<IStreamEngine> m_streamEngine;
    std::optional<StreamRequest> m_streamRequest;
    std::thread m_streamThread;
    bool m_streamNeedsReload = false;
    std::unique_ptr<IVad> m_vad;
    subtitle::LiveConfig m_live;
    std::string m_diagConfig;
    int m_loadedThreads = 0;
    // 静音水位边距：VAD 之后仍可能回溯出的最早段起点距 fedUpto 的上界（见 handleLoad）。
    int64_t m_quietMargin16k = 0;

    Shared m_sh;
    std::thread m_decodeThread;
    bool m_decodeRefineMode = false;
    std::unique_ptr<SpoolTailReader> m_reader;

    std::thread m_hbThread;
    std::atomic<bool> m_hbStop{false};
    std::atomic<int> m_state{kStateIdle};
    std::atomic<double> m_decodeMsTotal{0.0};
    std::atomic<bool> m_jobActive{false};
};

void HostRuntime::sendError(subtitle::JobId job, subtitle::Status st)
{
    diag(job, "error code=", static_cast<int>(st.code));
    m_io.write(subtitle::proto::Error{job, static_cast<int>(st.code), st.message});
}

void HostRuntime::handleLoad(const subtitle::proto::Load &ld)
{
    setState(kStateLoading);
    stopDecodeThread();   // 引擎/vad 将被替换，旧解码线程不得再触碰

    const std::string engineId = ld.request.engineId.empty() ? m_opt.engine : ld.request.engineId;
    std::string fakeOpts = ld.fakeOptions.empty() ? m_opt.fakeOptions : ld.fakeOptions;
    std::string streamOpts;
    if (ld.request.stream) {
        auto split = splitStreamOptions(fakeOpts);
        fakeOpts = std::move(split.first);
        streamOpts = std::move(split.second);
    }
    m_streamEngine.reset();
    m_streamRequest.reset();
    m_streamNeedsReload = false;
    { std::lock_guard<std::mutex> lock(m_sh.mu); m_sh.streamFailed = false; }
    if (!fakeOpts.empty() && engineId == "fake" && fakeEngineAllowed()) {
        FakeEngineOptions fo;
        subtitle::Status st;
        if (parseFakeOptions(fakeOpts, fo, &st) && fo.illegalInstr)
            injectIllegalInstrExit();
    }

    subtitle::Status st;
    auto engine = createEngine(engineId, fakeOpts, &st);
    if (!engine) {
        sendError(0, st);
        setState(kStateIdle);
        return;
    }
    auto vad = createVad(ld.request, &st);
    if (!vad) {
        sendError(0, st);
        setState(kStateIdle);
        return;
    }

    const int64_t t0 = nowMs();
    std::string backend;
    st = engine->load(ld.request, &backend);
    if (!st.ok()) {
        sendError(0, st);
        setState(kStateIdle);
        return;
    }
    const int64_t loadMs = nowMs() - t0;

    m_engine = std::move(engine);
    m_vad = std::move(vad);
    m_live = ld.live;
    m_loadedThreads = ld.request.threads;
    // Silero（sherpa）报开段时段起点回退 minSpeech + 2 个 512 窗，再外扩 speechPad；
    // EnergyVad 未成段的语音游程 ≤ minSpeech，残帧 < 512。另留 1 个 512 窗余量。
    m_quietMargin16k = (static_cast<int64_t>(std::max(0, ld.request.vad.minSpeechMs))
                        + std::max(0, ld.request.vad.speechPadMs)) * subtitle::kAsrSamplesPerMs
                       + 3 * 512;
    // Identifiers only: never log model directories, prompts or environment values.
    const auto identifier = [](const std::string &value) {
        return value.size() <= 80 && value.find_first_not_of(
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") == std::string::npos
            ? value : std::string("<non-identifier>");
    };
    std::ostringstream config;
    config << "engine=" << identifier(engineId) << " model=" << identifier(ld.request.modelId)
           << " backend=" << identifier(backend) << " threads=" << m_loadedThreads
           << " partialIntervalMs=" << m_live.partialIntervalMs << " maxSegmentMs=" << m_live.maxSegmentMs
           << " vad.threshold=" << ld.request.vad.threshold << " vad.minSpeechMs=" << ld.request.vad.minSpeechMs
           << " vad.minSilenceMs=" << ld.request.vad.minSilenceMs << " vad.speechPadMs=" << ld.request.vad.speechPadMs
           << " vad.maxSegmentMs=" << ld.request.vad.maxSegmentMs;
    m_diagConfig = config.str();
    subtitle::proto::Loaded loaded{backend.empty() ? std::string("cpu") : backend, loadMs, ""};
    if (ld.request.stream) {
        const auto start = nowMs();
        try {
            const auto &source = *ld.request.stream;
            StreamRequest request;
            request.engineId = source.engineId;
            request.modelId = source.modelId;
            request.modelDir = source.modelDir;
            request.kind = source.kind;
            request.threads = 1;
            request.endpoint = {source.endpoint.rule1SilenceMs, source.endpoint.rule2SilenceMs,
                                source.endpoint.rule3MaxMs};
            request.fakeOptions = std::move(streamOpts);
            m_streamRequest = std::move(request);
            loaded.streamFallbackReason = loadStreamEngine();
        } catch (const std::bad_alloc &) { loaded.streamFallbackReason = "oom"; }
          catch (...) { loaded.streamFallbackReason = "load"; }
        if (loaded.streamFallbackReason.empty()) loaded.streamLoadMs = nowMs() - start;
        else m_streamEngine.reset();
    }
    setState(kStateIdle);
    m_io.write(loaded);
}

std::string HostRuntime::loadStreamEngine()
try
{
    const auto &request = *m_streamRequest;
    if (request.kind != "zipformer2-ctc" && request.kind != "transducer" && request.kind != "paraformer")
        return "kind";
    subtitle::Status st;
    auto engine = createStreamEngine(request.engineId, request.fakeOptions, &st);
    if (!engine) return streamLoadReason(st.code);
    std::string backend;
    st = engine->load(request, &backend);
    if (!st.ok()) return streamLoadReason(st.code);
    m_streamEngine = std::move(engine);
    m_streamNeedsReload = false;
    return {};
}
catch (const std::bad_alloc &) { return "oom"; }
catch (...) { return "load"; }

void HostRuntime::handleOpen(const subtitle::proto::Open &op)
{
    stopDecodeThread();
    if (!m_engine || !m_vad) {
        sendError(op.jobId,
                  subtitle::Status::error(subtitle::ErrorCode::NotReady, "open before load"));
        return;
    }
    m_reader = std::make_unique<SpoolTailReader>();
    subtitle::Status st = m_reader->open(op.spoolPath);
    if (!st.ok()) {
        m_reader.reset();
        sendError(op.jobId, st);
        return;
    }
    m_reader->setCommitted(op.committed16k);

    JobInfo job;
    job.id = op.jobId;
    job.live = op.live;
    job.resumeFrom16k = std::max<int64_t>(0, op.resumeFrom16k);
    job.spoolPath = op.spoolPath;
    job.committed16k = op.committed16k;
    m_decodeMsTotal.store(0.0, std::memory_order_relaxed);
    m_jobActive.store(true, std::memory_order_relaxed);
    setState(kStateDecoding);
    {
        std::lock_guard<std::mutex> lock(m_sh.mu);
        m_sh.streamActive = m_streamEngine && !m_sh.streamFailed && op.live;
        m_sh.lastPartialIntervalMs = m_live.partialIntervalMs;
    }
    if (m_sh.streamActive && m_streamNeedsReload)
        job.streamLoadFault = loadStreamEngine();
    // 先确定 streamActive 再启动 SSM；重开时先重载已取消的流式引擎，再交工作线程使用。
    if (m_sh.streamActive)
        m_streamThread = std::thread([this, job] { streamLoopLive(job); });
    startDecodeLive(job);
}

void HostRuntime::handleRefine(const subtitle::proto::Refine &rf)
{
    stopDecodeThread();
    if (!m_engine) {
        sendError(rf.jobId, subtitle::Status::error(subtitle::ErrorCode::NotReady, "refine before load"));
        return;
    }
    m_reader = std::make_unique<SpoolTailReader>();
    subtitle::Status st = m_reader->open(rf.spoolPath);
    if (!st.ok()) {
        m_reader.reset();
        sendError(rf.jobId, st);
        return;
    }
    m_reader->setCommitted(INT64_MAX);   // 精修读的是已定稿的完整 spool
    m_jobActive.store(true, std::memory_order_relaxed);
    setState(kStateDecoding);
    startDecodeRefine(rf);
}

void HostRuntime::startHeartbeat()
{
    m_hbThread = std::thread([this] {
        int64_t seq = 0;
        int64_t nextAt = nowMs();
        while (!m_hbStop.load(std::memory_order_relaxed)) {
            const int64_t now = nowMs();
            if (now < nextAt) {
                std::this_thread::sleep_for(std::chrono::milliseconds(
                    static_cast<int>(std::min<int64_t>(nextAt - now, 20))));
                continue;
            }
            nextAt = now + subtitle::proto::kHeartbeatIntervalMs;
            if (m_hbStop.load(std::memory_order_relaxed))
                break;
            if (fakeHangAllActive().load(std::memory_order_relaxed))
                continue;   // hangAll 注入：hb 停
            const int s = m_state.load(std::memory_order_relaxed);
            const char *state = s == kStateLoading ? "loading"
                                : s == kStateDecoding ? "decoding"
                                : s == kStatePaused ? "paused"
                                                    : "idle";
            m_io.write(subtitle::proto::Heartbeat{seq++, state, currentRssMb()});
        }
    });
}

void HostRuntime::stopHeartbeat()
{
    m_hbStop.store(true, std::memory_order_relaxed);
    if (m_hbThread.joinable())
        m_hbThread.join();
}

void HostRuntime::startDecodeLive(JobInfo job)
{
    m_decodeRefineMode = false;
    m_decodeThread = std::thread([this, job] { decodeLoopLive(job); });
}

void HostRuntime::startDecodeRefine(subtitle::proto::Refine rf)
{
    m_decodeRefineMode = true;
    m_decodeThread = std::thread([this, rf = std::move(rf)] { decodeLoopRefine(rf); });
}

void HostRuntime::stopDecodeThread()
{
    if (m_decodeThread.joinable()) diag(0, "control received stopDecodeThread");
    {
        std::lock_guard<std::mutex> lock(m_sh.mu);
        m_sh.stop = true;
    }
    m_sh.cv.notify_all();
    if (m_engine)
        m_engine->requestCancel();
    if (m_streamEngine && m_streamThread.joinable())
        m_streamEngine->requestCancel();
    if (m_streamThread.joinable()) {
        m_streamThread.join();
        m_streamNeedsReload = true;
    }
    if (m_decodeThread.joinable())
        m_decodeThread.join();
    std::lock_guard<std::mutex> lock(m_sh.mu);
    m_sh.cmds.clear();
    m_sh.streamActive = false;
    m_sh.streamFaultPending = false;
    m_sh.streamSplices.clear();
    m_sh.streamRevision = 0;
    m_sh.paused = false;
    m_sh.pauseRevision = 0;
    m_sh.cancelled = false;
    m_sh.finishing = false;
    m_sh.finishTotal = 0;
    m_sh.stop = false;
}

// 第二个解码线程：只持有 reader#2 和自己的 StreamChannel；锁内仅取控制快照/发消息，
// 文件读取、推理及取消后的 join 均不持有控制锁。hb 与定稿不等待流式推理。
void HostRuntime::streamLoopLive(JobInfo job)
{
    auto closeReader = [](SpoolTailReader *reader) { reader->close(); delete reader; };
    std::unique_ptr<SpoolTailReader, decltype(closeReader)> reader(nullptr, closeReader);
    int64_t audio16k = 0;
    std::unique_ptr<StreamChannel> channel;
    const char *fault = "engine";
    try {
        struct StreamStats {
            HostRuntime &host;
            subtitle::JobId jobId;
            const int64_t &audio16k;
            const int64_t startMs = nowMs();
            int64_t lastSummaryMs = startMs, seq = 0;
            int64_t jumps = 0, skippedMs = 0, slowSteps = 0, maxStepMs = 0;
            double decodeMsTotal = 0;

            bool shouldLogDetail() const
            {
                constexpr int64_t limit = 600;
                const auto count = jumps + slowSteps;
                if (count == limit + 1)
                    host.diag(jobId, "stream capped jumps=", jumps, " slowSteps=", slowSteps);
                return count <= limit;
            }

            void summary(int64_t atMs, bool final)
            {
                host.diag(jobId, "stream summary seq=", ++seq, " final=", int(final), " elapsedMs=", atMs - startMs,
                          " jumps=", jumps, " skippedMs=", skippedMs, " slowSteps=", slowSteps, " maxStepMs=", maxStepMs,
                          " decodeMsTotal=", std::llround(decodeMsTotal), " audioMs=", audio16k / 16);
                lastSummaryMs = atMs;
            }

            ~StreamStats()
            {
                try {
                    summary(nowMs(), true);
                } catch (...) {}
            }
        } stats{*this, job.id, audio16k};
        if (!job.streamLoadFault.empty()) throw std::runtime_error("stream reload failed");
        reader.reset(new SpoolTailReader);
        auto st = reader->open(job.spoolPath);
        if (!st.ok()) { fault = "reader"; throw std::runtime_error("stream reader open failed"); }
        channel = std::make_unique<StreamChannel>(*m_streamEngine,
            [&reader, &audio16k](int64_t begin, int64_t end, std::vector<float> &pcm) {
                auto status = reader->read(begin, end, pcm);
                if (status.ok()) audio16k += end - begin;
                return status;
            }, job.resumeFrom16k, job.committed16k);
        uint64_t revision = 0;
        std::vector<int64_t> splices;
        for (;;) {
            StreamChannelInput input;
            {
                std::unique_lock<std::mutex> lock(m_sh.mu);
                m_sh.cv.wait_for(lock, std::chrono::milliseconds(20), [&] {
                    return m_sh.stop || m_sh.cancelled || m_sh.finishing
                        || revision != m_sh.streamRevision;
                });
                if (m_sh.stop || m_sh.cancelled) return;
                revision = m_sh.streamRevision;
                input.committed16k = m_reader->committed();
                input.splices.swap(m_sh.streamSplices);
                input.enabled = !m_sh.paused && m_sh.lastPartialIntervalMs > 0;
                input.finishing = m_sh.finishing;
                input.total16k = m_sh.finishTotal;
            }
            // 未到达的 splice 必须保留到下一次快照，不能因分批 append 丢失。
            splices.insert(splices.end(), input.splices.begin(), input.splices.end());
            input.splices = splices;
            reader->setCommitted(input.committed16k);
            std::vector<StreamEvent> events;
            const auto pos0 = channel->position16k();
            const auto utt0 = channel->utterance();
            const auto startedMs = nowMs();
            const auto committed = input.finishing ? std::min(input.committed16k, input.total16k)
                                                   : input.committed16k;
            st = channel->step(input, events);
            const auto pos1 = channel->position16k();
            const auto utt1 = channel->utterance();
            const auto afterMs = nowMs();
            const auto stepMs = afterMs - startedMs;
            const auto movedMs = (pos1 - pos0) / 16;
            stats.maxStepMs = std::max(stats.maxStepMs, stepMs);
            for (const auto &event : events)
                stats.decodeMsTotal += event.decodeMs;
            if (committed - pos0 > 48000 && utt1 == utt0 + 1 && pos1 == committed - 8000 && events.empty()) {
                ++stats.jumps;
                stats.skippedMs += movedMs;
                if (stats.shouldLogDetail())
                    diag(job.id, "stream jump utt=", utt1, " fromPos=", pos0, " toPos=", pos1,
                         " committed=", committed, " skippedMs=", movedMs);
            }
            if (stepMs >= 1000) {
                ++stats.slowSteps;
                if (stats.shouldLogDetail())
                    diag(job.id, "stream slowStep ms=", stepMs, " fromPos=", pos0, " toPos=", pos1,
                         " readMs=", movedMs, " utt=", utt1, " events=", events.size());
            }
            if (afterMs - stats.lastSummaryMs >= kStreamSummaryPeriodMs)
                stats.summary(afterMs, false);
            if (!st.ok()) { fault = "reader"; throw std::runtime_error("stream step failed"); }
            splices.erase(std::remove_if(splices.begin(), splices.end(), [&](int64_t at) {
                return at < channel->position16k();
            }), splices.end());
            {
                std::lock_guard<std::mutex> lock(m_sh.mu);
                if (m_sh.stop || m_sh.cancelled) return;
                for (auto &event : events) {
                    // 命令在推理期间到达：不再发送普通更新，下一轮由驱动器收尾。
                    if ((m_sh.lastPartialIntervalMs <= 0 || m_sh.paused) && !event.endpoint) continue;
                    subtitle::StreamUpdate update;
                    update.job = job.id;
                    update.utt = event.utt;
                    update.begin16k = event.b16k;
                    update.upto16k = event.upto16k;
                    update.text = std::move(event.text);
                    update.tokens = std::move(event.tokens);
                    update.endpoint = event.endpoint;
                    update.decodeMs = event.decodeMs;
                    m_io.write(subtitle::proto::StreamMsg{std::move(update)});
                }
            }
            // 关闭的通道已在 step 中收尾；finish 不要求它追赶暂停期间的音频。
            if (channel->done() || (input.finishing && !input.enabled)) return;
        }
    } catch (const std::bad_alloc &) { fault = "oom"; }
      catch (...) {} // 流式异常不得跨线程终止宿主，也不向定稿通道发 error。
    {
        std::lock_guard<std::mutex> lock(m_sh.mu);
        if (m_sh.stop || m_sh.cancelled) return;
        // 先送唯一 fault，再允许 SSM 恢复 partial；同一次 load 不自动复活流式。
        subtitle::StreamUpdate update;
        update.job = job.id;
        update.utt = channel ? channel->utterance() : 0;
        update.begin16k = channel ? channel->begin16k()
                                 : std::max(job.resumeFrom16k, job.committed16k - 32000);
        update.upto16k = channel ? channel->position16k() : update.begin16k;
        update.fault = fault;
        m_io.write(subtitle::proto::StreamMsg{std::move(update)});
        m_sh.streamActive = false;
        m_sh.streamFailed = true;
        m_sh.streamFaultPending = true;
        diag(job.id, "[SubDiag:stream] fault=", fault,
             " fallbackPartialIntervalMs=", m_sh.lastPartialIntervalMs);
    }
    m_sh.cv.notify_all();
}

void HostRuntime::decodeLoopLive(JobInfo job)
{
    // 段 ID 接续（subtitle_types.h SegId 契约「重启后从 resume 处继续编号」）：不加协议字段，
    // 由 open.resumeFrom16k 确定性推出起始编号 firstId = resumeFrom16k。依据：
    // - 单调 / 不回退：同一次 open 内 id 在 [firstId, firstId+c) 连续分配，每个已终结段占
    //   [b,e) ≥ 1 个不重叠样本，故下一次 open 的 resumeFrom16k（= 已接受 final 的 end16k）
    //   严格大于本次 open 用过的全部 id；跨多次重启归纳成立。
    // - 同段不冲突：重启后 VAD 从静音初始化，段起点 ≥ resumeFrom16k（minBegin 钳制），
    //   新 id ≥ resumeFrom16k > 历史全部 id；与重启前同一段的编号相比只增不减。
    // - 故障注入（crashAtSeg 等）保持按本地段号计数，见 fakeInjectionSegBase。
    diag(job.id, "start ", m_diagConfig);
    SegmentStateMachine ssm;
    ssm.configure(m_live, job.resumeFrom16k, job.resumeFrom16k);
    {
        std::lock_guard<std::mutex> lock(m_sh.mu);
        if (m_sh.streamActive) ssm.setPartialIntervalMs(0);
    }
    fakeInjectionSegBase().store(job.resumeFrom16k, std::memory_order_relaxed);
    m_vad->reset(job.resumeFrom16k);

    int64_t fedUpto = job.resumeFrom16k;
    bool finishApplied = false;
    bool aborted = false;
    subtitle::SegId partialSeg = -1;
    uint32_t partialSeq = 0;
    std::vector<float> pcm;
    std::vector<std::pair<int64_t, int64_t>> closed;
    // splice 按位置排队：先把音频喂到拼接点、再强制封口（IO 线程可能在解码线程观察到语音
    // 开始之前就已送达 splice，若立即应用会是 no-op）。到达顺序即位置顺序（主进程按序发送）。
    std::deque<int64_t> pendingSplices;
    int64_t diagAt = nowMs(), lastB = -1, lastE = -1;
    uint64_t partialCount = 0, repeated = 0, finalCount = 0, pauseRevision = 0;
    uint64_t partialErrors = 0, partialErrorsTotal = 0;   // WP-B1：本 summary 窗口 / 本次 open 累计
    double partialMin = 0, partialMax = 0, partialSum = 0;
    std::string finalRanges;
    int64_t lastCommitted = fedUpto, lastFinishTotal = 0;
    bool lastFinishing = false, doneSent = false;
    // 已发 progress 的最大 done16k 与最近一次发送时刻（final 与静音水位共用，保证 done16k 单调）。
    int64_t progressSent16k = job.resumeFrom16k, progressAtMs = nowMs();
    auto summary = [&](bool finishing, int64_t total, bool force) {
        const auto now = nowMs();
        if (!force && now - diagAt < 5000) return;
        size_t pending; bool paused;
        { std::lock_guard<std::mutex> lock(m_sh.mu); pending = m_sh.cmds.size(); paused = m_sh.paused; }
        diag(job.id, "summary windowMs=", now - diagAt, " reader=", m_reader->committed(),
             " committed=", lastCommitted, " fedUpto=", fedUpto, " finishTotal=", total,
             " finishing=", finishing, " finishApplied=", finishApplied, " paused=", paused,
             " pendingCmds=", pending, " pendingSplices=", pendingSplices.size(),
             " partialN=", partialCount, " decodeMs.min/avg/max=", partialMin, '/',
             partialCount ? partialSum / static_cast<double>(partialCount) : 0, '/', partialMax,
             " partial.id/b16k/e16k/seq=", partialSeg, '/', lastB, '/', lastE, '/', partialSeq,
             " repeatedRange=", repeated, " partialErrors=", partialErrors, '/', partialErrorsTotal,
             " finalN=", finalCount, " final.id/b/e/decodeMs=", finalRanges,
             " done.finishing/applied/fed/idle/vadQuiet=", finishing, '/', finishApplied, '/',
             fedUpto >= total, '/', ssm.idle(), '/', !m_vad->inSpeech());
        diagAt = now; partialCount = repeated = finalCount = partialErrors = 0;
        partialMin = partialMax = partialSum = 0; finalRanges.clear();
    };
    auto applyCommands = [&] {
        for (const Shared::Cmd &cmd : m_sh.cmds) {
            if (cmd.kind == Shared::Cmd::Splice) {
                pendingSplices.push_back(cmd.a);
                diag(job.id, "control queued splice at16k=", cmd.a);
            } else {
                ssm.setPartialIntervalMs(m_sh.streamActive ? 0 : static_cast<int>(cmd.a));
                diag(job.id, "control applied setLevel partialIntervalMs=", cmd.a,
                     " threadsUnchanged=", m_loadedThreads);
            }
        }
        m_sh.cmds.clear();
        if (m_sh.streamFaultPending) {
            ssm.setPartialIntervalMs(m_sh.lastPartialIntervalMs);
            m_sh.streamFaultPending = false;
        }
        if (pauseRevision != m_sh.pauseRevision) {
            diag(job.id, "control observed pause/resume paused=", m_sh.paused,
                 " revision=", m_sh.pauseRevision, " requestsSinceObserved=", m_sh.pauseRevision - pauseRevision);
            pauseRevision = m_sh.pauseRevision;
        }
    };

    for (; !aborted;) {
        bool finishing = false;
        int64_t finishTotal = 0;
        {
            std::unique_lock<std::mutex> lock(m_sh.mu);
            m_sh.cv.wait_for(lock, std::chrono::milliseconds(20), [this] {
                return m_sh.stop || m_sh.cancelled || m_sh.finishing || !m_sh.cmds.empty() || m_sh.streamFaultPending;
            });
            if (m_sh.stop || m_sh.cancelled) {
                diag(job.id, "control applied stop=", m_sh.stop, " cancel=", m_sh.cancelled);
                break;
            }
            applyCommands();
            if (m_sh.paused) {
                diag(job.id, "pause wait enter");
                setState(kStatePaused);
                m_sh.cv.wait(lock, [this] {
                    return m_sh.stop || m_sh.cancelled || m_sh.finishing || !m_sh.paused
                        || !m_sh.cmds.empty() || m_sh.streamFaultPending;
                });
                diag(job.id, "pause wait exit paused=", m_sh.paused, " finish=", m_sh.finishing,
                     " stop=", m_sh.stop, " cancel=", m_sh.cancelled);
                if (m_sh.stop || m_sh.cancelled) {
                    diag(job.id, "control applied stop=", m_sh.stop, " cancel=", m_sh.cancelled);
                    break;
                }
                applyCommands();
                setState(kStateDecoding);
            }
            finishing = m_sh.finishing;
            finishTotal = m_sh.finishTotal;
            lastFinishing = finishing; lastFinishTotal = finishTotal;
        }

        // ---- 尾随读取新增音频并喂 VAD（不越过最近的拼接点）----
        // 先喂后 finish：finish 生效前，已提交（committed16k / total16k 以内）样本必须全部
        // 过 VAD，否则 finish 抢跑会把末尾语音整段丢掉（C2 问题 2）。
        int64_t committed = m_reader->committed();
        if (finishing)
            committed = std::min(committed, finishTotal);
        if (!pendingSplices.empty())
            committed = std::min(committed, pendingSplices.front());
        lastCommitted = committed;
        if (fedUpto < committed) {
            subtitle::Status st = m_reader->read(fedUpto, committed, pcm);
            if (!st.ok()) {
                sendError(job.id, st);
                break;
            }
            m_vad->feed(pcm.data(), pcm.size(), fedUpto, closed);
            fedUpto = committed;
            // closed 段自带 [b, e)，成对通知（段可能在一批 feed 内完整开合，不能只靠 inSpeech() 补开段）。
            for (const auto &seg : closed) {
                ssm.onSpeechStart(seg.first);
                ssm.onSpeechEnd(seg.second);
            }
            closed.clear();
            // 仍未封口的段在此开段（partial 调度 / 后续 splice 封口都需要 ssm 已开段）；
            // ssm 已开段时 onSpeechStart 是 no-op（maxSegment 强切后 ssm 已在切点重开）。
            if (m_vad->inSpeech())
                ssm.onSpeechStart(m_vad->openSegmentBegin16k());
        }
        // 拼接点：音频已喂到该位置、VAD 状态已反映 [0, at)，现在强制封口。
        while (!pendingSplices.empty() && fedUpto >= pendingSplices.front()) {
            const int64_t at = pendingSplices.front();
            pendingSplices.pop_front();
            m_vad->forceCut(at);
            ssm.onSplice(at);
            diag(job.id, "control applied splice at16k=", at, " fedUpto=", fedUpto);
        }

        // ---- finish：音频已喂到 committed / total16k，现在封口（自然端点，不标 forcedCut）----
        if (finishing && !finishApplied) {
            m_vad->finish(closed);
            for (const auto &seg : closed) {
                ssm.onSpeechStart(seg.first);
                ssm.onSpeechEnd(seg.second);
            }
            closed.clear();
            ssm.onFinish(finishTotal);
            finishApplied = true;
            diag(job.id, "control applied finish total16k=", finishTotal, " fedUpto=", fedUpto);
            summary(finishing, finishTotal, true);
        }

        // ---- 出 partial / final ----
        unsigned finalsDrained = 0;
        for (;;) {
            const auto act = ssm.next(committed, nowMs(), false);
            if (act.kind == SegmentStateMachine::Action::None)
                break;
            if (act.e16k <= act.b16k)
                continue;
            if (act.kind == SegmentStateMachine::Action::Partial) {
                const uint32_t seq = act.id == partialSeg ? partialSeq + 1 : 0;
                subtitle::Status st = m_reader->read(act.b16k, act.e16k, pcm);
                if (!st.ok()) {
                    sendError(job.id, st);
                    aborted = true;
                    break;
                }
                m_io.write(subtitle::proto::Busy{job.id, "partial", act.b16k, act.e16k});
                subtitle::FinalSegment tmp;
                tmp.id = act.id;
                tmp.begin16k = act.b16k;
                tmp.end16k = act.e16k;
                st = m_engine->recognize(pcm.data(), pcm.size(), RecognizeKind::Partial, tmp);
                if (!st.ok()) {
                    // WP-B1：partial 只是显示，识别失败只丢弃这一次（不发 error、不中止 Job），
                    // final / SRT 照常；失败不占 seq、不计 decodeMs 与 O8 预算。
                    ++partialErrorsTotal;
                    if (!partialErrors++)
                        diag(job.id, "partial dropped id=", act.id, " b16k=", act.b16k, " e16k=", act.e16k,
                             " code=", static_cast<int>(st.code), " partialErrors=", partialErrorsTotal);
                    break;
                }
                partialSeg = act.id;
                partialSeq = seq;
                // partial 也是解码开销：decodeMsTotal 是总解码耗时（供 RTF EWMA，协议 §4 progress），
                // 只计 final 会低估 RTF（C2 问题 4）。
                m_decodeMsTotal.store(m_decodeMsTotal.load(std::memory_order_relaxed) + tmp.decodeMs,
                                      std::memory_order_relaxed);
                ssm.onPartialDecoded(act.id, tmp.decodeMs);   // O8：段内 partial 解码预算
                subtitle::PartialSegment p;
                p.job = job.id;
                p.id = act.id;
                p.begin16k = act.b16k;
                p.upto16k = act.e16k;
                p.text = tmp.text;
                p.tokens = tmp.words;
                p.seq = seq;
                m_io.write(subtitle::proto::PartialMsg{p});
                if (lastB == act.b16k && lastE == act.e16k) {
                    if (!repeated) diag(job.id, "anomaly repeated partial b16k=", lastB, " e16k=", lastE);
                    ++repeated;
                }
                lastB = act.b16k; lastE = act.e16k;
                partialMin = partialCount ? std::min(partialMin, double(tmp.decodeMs)) : tmp.decodeMs;
                partialMax = std::max(partialMax, double(tmp.decodeMs)); partialSum += tmp.decodeMs; ++partialCount;
                // One partial per outer iteration: refresh controls and the reader watermark
                // even when recognize() takes longer than the partial interval.
                break;
            } else {
                subtitle::Status st = m_reader->read(act.b16k, act.e16k, pcm);
                if (!st.ok()) {
                    sendError(job.id, st);
                    aborted = true;
                    break;
                }
                m_io.write(subtitle::proto::Busy{job.id, "final", act.b16k, act.e16k});
                subtitle::FinalSegment f;
                f.job = job.id;
                f.id = act.id;
                f.begin16k = act.b16k;
                f.end16k = act.e16k;
                f.forcedCut = act.forcedCut;
                f.pass = 1;
                st = m_engine->recognize(pcm.data(), pcm.size(), RecognizeKind::Final, f);
                if (!st.ok()) {
                    sendError(job.id, st);
                    aborted = true;
                    break;
                }
                m_decodeMsTotal.store(m_decodeMsTotal.load(std::memory_order_relaxed) + f.decodeMs,
                                      std::memory_order_relaxed);
                ++finalCount;
                // Emit at most eight ranges per summary, including during catch-up.
                {
                    std::ostringstream range;
                    range << f.id << '/' << f.begin16k << '/' << f.end16k << '/' << f.decodeMs << ';';
                    finalRanges += range.str();
                }
                m_io.write(subtitle::proto::FinalMsg{f});
                m_io.write(subtitle::proto::Progress{job.id, act.e16k,
                                                     m_decodeMsTotal.load(std::memory_order_relaxed)});
                progressSent16k = std::max(progressSent16k, act.e16k);
                progressAtMs = nowMs();
                summary(finishing, finishTotal, finalCount >= 8);
                // Finals still drain in batches, but a pending control wins between decodes.
                std::lock_guard<std::mutex> lock(m_sh.mu);
                if (++finalsDrained >= 8 || m_sh.stop || m_sh.cancelled || !m_sh.cmds.empty()
                    || m_sh.paused || m_sh.finishing != finishing)
                    break;
            }
        }
        if (aborted)
            break;

        // ---- 静音水位 progress ----
        // VAD 已消费、确定不会再成段的音频也算处理完；否则 runner 的 lag（committed − done）会把
        // 静音算成积压。只在录制中完全静音（无开段、无待出 final、VAD 不在段内）时推进，水位
        // 退到 fedUpto − m_quietMargin16k，不越过之后可能回溯出的段起点；说话期间 done 仍只随 final 走。
        if (!finishing && ssm.idle() && !m_vad->inSpeech()) {
            const int64_t quiet = fedUpto - m_quietMargin16k;
            const int64_t now = nowMs();
            if (quiet > progressSent16k && now - progressAtMs >= 1000) {
                m_io.write(subtitle::proto::Progress{job.id, quiet,
                                                     m_decodeMsTotal.load(std::memory_order_relaxed)});
                progressSent16k = quiet;
                progressAtMs = now;
            }
        }

        const bool done = finishing && finishApplied && fedUpto >= finishTotal && ssm.idle() && !m_vad->inSpeech();
        summary(finishing, finishTotal, done);
        if (done) {
            doneSent = true;
            diag(job.id, "done sent");
            m_io.write(subtitle::proto::Done{job.id});
            break;
        }
    }

    {
        std::lock_guard<std::mutex> lock(m_sh.mu);
        if (m_sh.cancelled)
            m_io.write(subtitle::proto::Cancelled{job.id});
    }
    if (!doneSent) summary(lastFinishing, lastFinishTotal, true);
    diag(job.id, "decode exit aborted=", aborted);
    m_jobActive.store(false, std::memory_order_relaxed);
    setState(kStateIdle);
}

void HostRuntime::decodeLoopRefine(subtitle::proto::Refine rf)
{
    fakeInjectionSegBase().store(0, std::memory_order_relaxed);   // refine 段号来自请求，本就是调用方编号
    std::vector<float> pcm;
    for (const subtitle::proto::RefineSegment &seg : rf.segments) {
        bool stopNow = false;
        {
            std::lock_guard<std::mutex> lock(m_sh.mu);
            stopNow = m_sh.stop || m_sh.cancelled;
        }
        if (stopNow)
            break;
        subtitle::Status st = m_reader->read(seg.b16k, seg.e16k, pcm);
        if (!st.ok()) {
            sendError(rf.jobId, st);
            return;
        }
        m_io.write(subtitle::proto::Busy{rf.jobId, "refine", seg.b16k, seg.e16k});
        subtitle::FinalSegment f;
        f.job = rf.jobId;
        f.id = seg.id;
        f.begin16k = seg.b16k;
        f.end16k = seg.e16k;
        f.pass = 2;
        st = m_engine->recognize(pcm.data(), pcm.size(), RecognizeKind::Refine, f);
        if (!st.ok()) {
            sendError(rf.jobId, st);
            return;
        }
        m_io.write(subtitle::proto::FinalMsg{f});
    }
    {
        std::lock_guard<std::mutex> lock(m_sh.mu);
        if (m_sh.cancelled) {
            m_io.write(subtitle::proto::Cancelled{rf.jobId});
            m_jobActive.store(false, std::memory_order_relaxed);
            setState(kStateIdle);
            return;
        }
    }
    m_io.write(subtitle::proto::Done{rf.jobId});
    m_jobActive.store(false, std::memory_order_relaxed);
    setState(kStateIdle);
}

int HostRuntime::run()
{
#if defined(_WIN32)
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
#endif
    subtitle::Status st = m_io.install();
    if (!st.ok()) {
        std::fprintf(stderr, "subrec-asr: %s\n", st.message.c_str());
        return static_cast<int>(subtitle::ErrorCode::HostStartFailed);
    }

    if (fakeOptionsRequestIllegalInstr(m_opt))
        injectIllegalInstrExit();

    // ---- 握手 ----
    auto first = m_io.readCommand();
    if (!first)
        return m_io.hadProtocolError() ? static_cast<int>(subtitle::ErrorCode::HostProtocolError)
                                       : subtitle::proto::kExitOk;
    if (const auto *hello = std::get_if<subtitle::proto::Hello>(&*first)) {
        if (hello->protocol != subtitle::proto::kProtocolVersion) {
            m_io.write(subtitle::proto::Error{0,
                                              static_cast<int>(subtitle::ErrorCode::HostVersionMismatch),
                                              "protocol version mismatch"});
            return subtitle::proto::kExitVersionMismatch;
        }
        if (hello->role != m_opt.role)
            std::fprintf(stderr, "subrec-asr: hello role '%s' != --role=%s (using --role)\n",
                         hello->role.c_str(), m_opt.role.c_str());
    } else {
        m_io.write(subtitle::proto::Error{
            0, static_cast<int>(subtitle::ErrorCode::HostProtocolError), "first message must be hello"});
        return static_cast<int>(subtitle::ErrorCode::HostProtocolError);
    }

    subtitle::proto::Hello reply;
    reply.role.clear();
    reply.version = SUBREC_ASR_VERSION;
    reply.backends = {"cpu"};
    reply.features = {"stream"};
    m_io.write(reply);
    startHeartbeat();

    // ---- 命令循环（IO 线程）----
    for (;;) {
        auto msg = m_io.readCommand();
        if (!msg) {
            m_ioProtocolError = m_io.hadProtocolError();   // 区分 stdin EOF（退出码 0）与协议错误
            break;
        }
        subtitle::proto::Message &m = *msg;
        if (!subtitle::proto::acceptedByRole(m, m_opt.role)) {
            m_io.write(subtitle::proto::Log{"warn",
                                            std::string("ignored command in role=") + m_opt.role + ": "
                                                + subtitle::proto::typeName(m)});
            continue;
        }
        if (std::holds_alternative<subtitle::proto::SetLevel>(m)
            || std::holds_alternative<subtitle::proto::Splice>(m)
            || std::holds_alternative<subtitle::proto::Pause>(m)
            || std::holds_alternative<subtitle::proto::Resume>(m)
            || std::holds_alternative<subtitle::proto::Finish>(m)
            || std::holds_alternative<subtitle::proto::Cancel>(m)
            || std::holds_alternative<subtitle::proto::Quit>(m)) {
            try { diag(0, "control received ", subtitle::proto::encode(m)); }
            catch (...) {} // Logging only; command dispatch must still proceed.
        }
        if (const auto *ld = std::get_if<subtitle::proto::Load>(&m)) {
            handleLoad(*ld);
        } else if (const auto *op = std::get_if<subtitle::proto::Open>(&m)) {
            handleOpen(*op);
        } else if (const auto *ap = std::get_if<subtitle::proto::Append>(&m)) {
            if (m_jobActive.load(std::memory_order_relaxed) && m_reader)
                m_reader->setCommitted(ap->committed16k);
            { std::lock_guard<std::mutex> lock(m_sh.mu); ++m_sh.streamRevision; }
            m_sh.cv.notify_all();
        } else if (const auto *sp = std::get_if<subtitle::proto::Splice>(&m)) {
            std::lock_guard<std::mutex> lock(m_sh.mu);
            m_sh.cmds.push_back({Shared::Cmd::Splice, sp->at16k});
            if (m_sh.streamActive) m_sh.streamSplices.push_back(sp->at16k);
            ++m_sh.streamRevision;
            m_sh.cv.notify_all();
        } else if (const auto *sl = std::get_if<subtitle::proto::SetLevel>(&m)) {
            std::lock_guard<std::mutex> lock(m_sh.mu);
            m_sh.cmds.push_back({Shared::Cmd::SetPartial, sl->partialIntervalMs});
            m_sh.lastPartialIntervalMs = sl->partialIntervalMs;
            ++m_sh.streamRevision;
            m_sh.cv.notify_all();
        } else if (std::holds_alternative<subtitle::proto::Pause>(m)) {
            std::lock_guard<std::mutex> lock(m_sh.mu);
            m_sh.paused = true;
            ++m_sh.pauseRevision;
            ++m_sh.streamRevision;
            m_sh.cv.notify_all();
        } else if (std::holds_alternative<subtitle::proto::Resume>(m)) {
            std::lock_guard<std::mutex> lock(m_sh.mu);
            m_sh.paused = false;
            ++m_sh.pauseRevision;
            ++m_sh.streamRevision;
            m_sh.cv.notify_all();
        } else if (const auto *fin = std::get_if<subtitle::proto::Finish>(&m)) {
            std::lock_guard<std::mutex> lock(m_sh.mu);
            m_sh.finishing = true;
            m_sh.finishTotal = fin->total16k;
            if (m_reader)
                m_reader->setCommitted(fin->total16k);
            m_sh.cv.notify_all();
        } else if (std::holds_alternative<subtitle::proto::Cancel>(m)) {
            {
                std::lock_guard<std::mutex> lock(m_sh.mu);
                m_sh.cancelled = true;
            }
            m_sh.cv.notify_all();
            if (m_engine)
                m_engine->requestCancel();
            if (m_streamEngine && m_streamThread.joinable())
                m_streamEngine->requestCancel();
            if (m_streamThread.joinable()) {
                m_streamThread.join();
                m_streamNeedsReload = true;
            }
        } else if (const auto *rf = std::get_if<subtitle::proto::Refine>(&m)) {
            handleRefine(*rf);
        } else if (std::holds_alternative<subtitle::proto::Quit>(m)) {
            break;
        }
        // Hello 重复发送：忽略。
    }

    stopDecodeThread();
    stopHeartbeat();
    return m_ioProtocolError ? static_cast<int>(subtitle::ErrorCode::HostProtocolError)
                             : subtitle::proto::kExitOk;
}

} // namespace

int runHost(const HostOptions &options)
{
    HostRuntime runtime(options);
    return runtime.run();
}

} // namespace asrhost
