// T16：真实宿主子进程的流式协议测试，全部使用合成音频与测试钩子，不依赖模型。
#include "host_driver.h"
#include "wav_builder.h"
#include "legacy/asr_protocol_89902bd.h"

#include <cmath>
#include <functional>
#include <thread>
#ifndef _WIN32
#include <csignal>
#endif

using namespace subtitle;
namespace {
using Messages = std::vector<proto::Message>;

struct Fixture {
    WavSpoolBuilder wav;
    HostSession host;
    std::string path = "t16-spool-" + std::to_string(
        std::chrono::high_resolution_clock::now().time_since_epoch().count()) + ".wav";
    explicit Fixture(const std::string &options = {})
    {
        CHECK(wav.create(path));
        host.start(options);
    }
    ~Fixture()
    {
        host.proc.kill();
        wav.close();
        std::error_code ec;
        std::filesystem::remove(std::filesystem::u8path(path), ec);
    }
    void close(bool eof = false)
    {
        if (eof) host.proc.closeStdin();
        else host.quit();
        const auto e = host.proc.waitForExit(4000);
        CHECK(!e.timedOut && !e.signaled && e.code == 0);
    }
    void audio(int ms, bool speech = true)
    {
        if (speech) wav.appendSpeechMs(ms);
        else wav.appendSilenceMs(ms);
        wav.flush();
        host.appendCommitted(wav.writtenSamples());
    }
};

proto::Load request(const std::string &options = {})
{
    proto::Load ld;
    ld.request.engineId = "fake";
    ld.request.threads = 1;
    ld.live.partialIntervalMs = 120;
    ld.live.maxSegmentMs = 20000;
    ld.request.stream.emplace();
    ld.request.stream->engineId = "fake";
    ld.request.stream->kind = "zipformer2-ctc";
    ld.request.stream->endpoint.rule1SilenceMs = 20000;
    ld.request.stream->endpoint.rule3MaxMs = 20000;
    ld.fakeOptions = options;
    return ld;
}

proto::Loaded load(HostSession &host, const proto::Load &ld)
{
    host.send(ld);
    proto::Message m;
    CHECK(host.waitFor("loaded", m, 4000));
    return std::get<proto::Loaded>(m);
}

void collect(HostSession &host, int ms, Messages &out)
{
    const auto until = HostSession::nowMs() + ms;
    while (HostSession::nowMs() < until) {
        proto::Message m;
        if (!host.readMsg(m, static_cast<int>(std::max<int64_t>(1, until - HostSession::nowMs())))) break;
        CHECK(!std::holds_alternative<proto::Error>(m));
        out.push_back(std::move(m));
    }
}

size_t count(const Messages &messages, const std::string &type)
{
    return static_cast<size_t>(std::count_if(messages.begin(), messages.end(), [&](const proto::Message &m) {
        return proto::typeName(m) == type;
    }));
}

std::vector<StreamUpdate> streams(const Messages &messages)
{
    std::vector<StreamUpdate> out;
    for (const auto &m : messages)
        if (const auto *stream = std::get_if<proto::StreamMsg>(&m)) out.push_back(stream->seg);
    return out;
}

void pump(Fixture &f, int ticks, Messages &out, bool speech = true)
{
    for (int i = 0; i < ticks; ++i) {
        f.audio(100, speech);
        collect(f.host, 100, out);
    }
}

void fallback(proto::Load ld, const std::string &reason)
{
    Fixture f;
    const auto loaded = load(f.host, ld);
    CHECK(!loaded.streamLoadMs.has_value());
    CHECK(loaded.streamFallbackReason == reason);
    f.wav.appendSpeechMs(1200);
    f.wav.flush();
    f.host.openJob(f.path, 0, f.wav.writtenSamples());
    Messages seen;
    collect(f.host, 500, seen);
    CHECK(count(seen, "partial") > 0);
    CHECK(count(seen, "stream") == 0);
    f.host.finishJob(f.wav.writtenSamples());
    proto::Message m;
    CHECK(f.host.waitFor("done", m, 4000, &seen));
    CHECK(count(seen, "final") == 1);
    f.close();
}
} // namespace

TEST(host_stream_hello_features)
{
    HostSession s;
    CHECK(s.proc.spawn(asrExe(), {"--engine=fake"}, {{"SUBREC_ASR_TEST_HOOKS", "1"}}));
    s.send(proto::Hello{});
    proto::Message m;
    CHECK(s.waitFor("hello", m, 4000));
    const auto &hello = std::get<proto::Hello>(m);
    CHECK(hello.features == std::vector<std::string>{"stream"});
    // hello 唯一允许新增的字段就是 features；其它字段经旧编码器逐字节一致。
    auto stripped = hello;
    stripped.features.clear();
    Status st;
    const auto old = proto_legacy::decode(proto::encode(m), &st);
    CHECK(old.has_value());
    CHECK(proto::encode(stripped) == proto_legacy::encode(*old));
    s.quit();
    CHECK(s.proc.waitForExit(4000).code == 0);
}

TEST(host_stream_load_ok)
{
    // 两个 fake 通道共用既有参数入口，流式键不得传给冻结的离线参数解析器。
    Fixture f("rtf=0,streamRtf=0,streamRevise=0");
    const auto result = load(f.host, request());
    CHECK(result.streamLoadMs.has_value() && *result.streamLoadMs >= 0);
    CHECK(result.streamFallbackReason.empty());
    f.close();
}
TEST(host_stream_load_fallback_kind)
{
    auto ld = request(); ld.request.stream->kind = "unknown"; fallback(ld, "kind");
}
TEST(host_stream_load_fallback_engine)
{
    auto ld = request(); ld.request.stream->engineId = "unknown"; fallback(ld, "engine");
}
TEST(host_stream_load_fallback_missing)
{
    // 无 sherpa 的构建也覆盖错误码映射；开启时另走真实文件解析路径。
    fallback(request("streamLoadFail=401"), "missing");
#ifdef SUBREC_ASR_HAS_SHERPA
    auto ld = request(); ld.request.stream->engineId = "sherpa-onnx";
    fallback(ld, "missing");
#endif
}
TEST(host_stream_load_fallback_load)
{
    fallback(request("streamLoadFail=303"), "load");
}
TEST(host_stream_load_fallback_oom)
{
    fallback(request("streamLoadFail=105"), "oom");
}

TEST(host_stream_live_false_no_thread)
{
    Fixture f;
    load(f.host, request("streamCrashAt=0"));
    f.host.openJob(f.path, 0, 0, 1, false);
    Messages seen;
    pump(f, 8, seen);
    CHECK(count(seen, "stream") == 0);
    CHECK(count(seen, "partial") > 0);
    f.host.finishJob(f.wav.writtenSamples());
    proto::Message m;
    CHECK(f.host.waitFor("done", m, 4000, &seen));
    CHECK(count(seen, "final") == 1);
    f.close();
}

TEST(host_stream_d1_setlevel)
{
    Fixture f;
    load(f.host, request());
    f.host.openJob(f.path, 0, 0);
    f.host.setPartialLevel(600, 0);
    Messages seen;
    pump(f, 12, seen);
    CHECK(count(seen, "stream") >= 3);
    CHECK(count(seen, "partial") == 0);
    for (const auto &m : seen)
        if (const auto *busy = std::get_if<proto::Busy>(&m)) CHECK(busy->kind != "partial");
    f.host.setPartialLevel(0);
    seen.clear();
    collect(f.host, 250, seen);
    const auto end = streams(seen);
    CHECK(end.size() == 1 && end.front().endpoint && !end.front().text.empty());
    seen.clear();
    pump(f, 12, seen);
    CHECK(count(seen, "stream") == 0 && count(seen, "partial") == 0);
    f.host.setPartialLevel(600, 0);
    pump(f, 8, seen);
    CHECK(count(seen, "stream") >= 2 && count(seen, "partial") == 0);
    f.close();
    // 未启用流式时仍按基线开关 partial。
    Fixture baseline;
    CHECK(baseline.host.loadFake(0, 20000));
    baseline.host.openJob(baseline.path, 0, 0);
    baseline.host.setPartialLevel(600, 0);
    seen.clear(); pump(baseline, 12, seen);
    CHECK(count(seen, "partial") > 0 && count(seen, "stream") == 0);
    baseline.close();
}

TEST(host_stream_d4_keepalive)
{
    Fixture f;
    load(f.host, request());
    f.host.openJob(f.path, 0, 0);
    Messages seen;
    pump(f, 50, seen, false);
    const auto updates = streams(seen);
    CHECK(updates.size() >= 4);
    int64_t previous = -1;
    for (const auto &u : updates) {
        CHECK(u.text.empty() && !u.endpoint && u.fault.empty());
        CHECK(u.upto16k > previous);
        previous = u.upto16k;
    }
    f.close();
}

TEST(host_stream_f7_fault)
{
    Fixture f;
    load(f.host, request("streamThrow=1"));
    f.host.openJob(f.path, 0, 0);
    f.host.setPartialLevel(600, 0);
    Messages seen;
    pump(f, 6, seen);
    f.host.spliceAt(f.wav.writtenSamples());
    pump(f, 18, seen);
    int faults = 0;
    bool sawPartialAfterFault = false;
    for (const auto &m : seen) {
        if (const auto *u = std::get_if<proto::StreamMsg>(&m)) {
            CHECK(faults == 0);
            if (!u->seg.fault.empty()) {
                ++faults;
                CHECK(u->seg.utt == 1 && u->seg.begin16k == 9600);
                CHECK(u->seg.upto16k >= u->seg.begin16k);
            }
        }
        if (std::holds_alternative<proto::PartialMsg>(m)) {
            CHECK(faults == 1);
            sawPartialAfterFault = true;
        }
    }
    CHECK(faults == 1 && sawPartialAfterFault);
    // 同一 load 下重新 open 也不能复活已经故障的通道。
    f.host.openJob(f.path, 0, f.wav.writtenSamples());
    seen.clear(); collect(f.host, 500, seen);
    CHECK(count(seen, "stream") == 0 && count(seen, "partial") > 0);
    f.close();
}

TEST(host_stream_hang_hb_continues)
{
    for (int closeMode = 0; closeMode < 3; ++closeMode) {
        Fixture f;
        load(f.host, request("streamHang=0"));
        f.wav.appendSpeechMs(900); f.wav.appendSilenceMs(1100); f.wav.flush();
        f.host.openJob(f.path, 0, f.wav.writtenSamples());
        Messages seen;
        collect(f.host, 2300, seen);
        CHECK(count(seen, "hb") >= 2);
        CHECK(count(seen, "final") == 1);
        CHECK(count(seen, "stream") == 0 && count(seen, "partial") == 0);
        if (closeMode == 2) {
            f.host.send(proto::Cancel{1});
            proto::Message m;
            CHECK(f.host.waitFor("cancelled", m, 4000));
        }
        f.close(closeMode == 1);
    }
}

TEST(host_stream_start_committed_minus_2s)
{
    for (const int64_t resume : {int64_t{0}, int64_t{144000}}) {
        Fixture f;
        load(f.host, request());
        f.wav.appendSpeechMs(10000); f.wav.flush();
        f.host.openJob(f.path, resume, f.wav.writtenSamples());
        proto::Message m;
        CHECK(f.host.waitFor("stream", m, 4000));
        const auto &u = std::get<proto::StreamMsg>(m).seg;
        CHECK(u.begin16k == std::max<int64_t>(resume, 128000));
        CHECK(u.utt == 0 && u.upto16k == 160000 && !u.text.empty());
        f.close();
    }
}

TEST(host_stream_utt_monotonic_text_cumulative)
{
    Fixture f;
    load(f.host, request());
    f.host.openJob(f.path, 0, 0, 73);
    Messages seen;
    pump(f, 8, seen);
    f.host.spliceAt(f.wav.writtenSamples());
    collect(f.host, 100, seen);
    pump(f, 8, seen);
    f.host.finishJob(f.wav.writtenSamples());
    collect(f.host, 400, seen);
    const auto updates = streams(seen);
    CHECK(updates.size() >= 5);
    int64_t utt = 0, upto = 0;
    std::string text;
    bool endpoint = false;
    for (const auto &u : updates) {
        CHECK(u.job == 73 && u.fault.empty() && u.upto16k >= upto);
        if (u.utt != utt) { CHECK(endpoint && u.utt == utt + 1); text.clear(); }
        CHECK(u.text.compare(0, text.size(), text) == 0);
        std::string tokens;
        for (const auto &w : u.tokens) {
            CHECK(w.beginMs >= u.begin16k / 16 && w.endMs <= u.upto16k / 16);
            tokens += w.text;
        }
        CHECK(tokens == u.text);
        if (u.utt == 0 && u.endpoint) CHECK(u.upto16k == 12800);
        text = u.text; utt = u.utt; upto = u.upto16k; endpoint = u.endpoint;
    }
    CHECK(utt == 1 && endpoint && upto == f.wav.writtenSamples());
    CHECK(count(seen, "done") == 1);
    f.close();
}

TEST(host_stream_throttle)
{
    Fixture f;
    load(f.host, request());
    f.host.openJob(f.path, 0, 0);
    // 快于音频时钟输入，确保文本一直变化；按协议到达时刻统计 200 ms 节流。
    std::vector<int64_t> times;
    for (int i = 0; i < 32; ++i) {
        f.audio(100);
        const auto until = HostSession::nowMs() + 50;
        while (HostSession::nowMs() < until) {
            proto::Message m;
            if (!f.host.readMsg(m, static_cast<int>(std::max<int64_t>(1, until - HostSession::nowMs())))) break;
            if (const auto *u = std::get_if<proto::StreamMsg>(&m)) {
                CHECK(!u->seg.endpoint);
                times.push_back(HostSession::nowMs());
            }
        }
    }
    CHECK(times.size() >= 5 && times.size() <= 9);
    for (size_t i = 1; i < times.size(); ++i) CHECK(times[i] - times[i - 1] >= 160);
    f.close();
}

TEST(host_stream_pause_finish_reopen)
{
    Fixture f;
    load(f.host, request());
    f.host.openJob(f.path, 0, 0);
    Messages seen; pump(f, 6, seen);
    f.host.send(proto::Pause{1});
    seen.clear(); collect(f.host, 200, seen);
    CHECK(streams(seen).size() == 1 && streams(seen).front().endpoint);
    seen.clear(); pump(f, 5, seen);
    CHECK(count(seen, "stream") == 0);
    f.host.send(proto::Resume{1});
    pump(f, 5, seen);
    CHECK(count(seen, "stream") > 0);
    f.host.setPartialLevel(0);
    collect(f.host, 200, seen);
    f.host.finishJob(f.wav.writtenSamples());
    proto::Message m;
    CHECK(f.host.waitFor("done", m, 4000));
    // 正常结束/取消后的引擎需要重新 load 清除取消，utt 从 0 重来。
    f.host.openJob(f.path, 0, f.wav.writtenSamples(), 2);
    CHECK(f.host.waitFor("stream", m, 4000));
    CHECK(std::get<proto::StreamMsg>(m).seg.job == 2);
    CHECK(std::get<proto::StreamMsg>(m).seg.utt == 0);
    f.close();
}

TEST(host_stream_backlog_jump)
{
    Fixture f;
    load(f.host, request());
    f.host.openJob(f.path, 0, 0);
    Messages seen; pump(f, 5, seen);
    CHECK(!streams(seen).empty());
    f.audio(5000);
    seen.clear(); collect(f.host, 400, seen);
    const auto updates = streams(seen);
    CHECK(!updates.empty());
    CHECK(updates.front().utt == 1);
    CHECK(updates.front().begin16k == f.wav.writtenSamples() - 8000);
    CHECK(updates.front().upto16k == f.wav.writtenSamples());
    f.close();
}

// T22 回退演练（T13 §6.5 T22 ④）：fake streamRtf 模拟慢 / 快流式模型。
// 断言只用宿主的确定性规则，不依赖调度时序（并行负载下 fake 的 wait 只会更慢、测试线程可能被饿住）：
// - 积压跳跃：读取前 committed − 位置 > 48000 才跳到 committed − 8000，所以一次跳跃的句首越过已发 upto16k 超过 40000；
//   非跳跃的新句（endpoint / splice / 暂停）句首恰好等于上一条已发 upto16k。
// - 一步最多读 3 s 积压（48000），所以同一句相邻两条 upto16k 的增量有上界（另给 1 s 余量容纳节流期内未单独发出的小步）。
//   主进程可见延迟峰值约为 积压 × (1 + rtf)，取决于挂钟，不在这里断言，见 T22 报告问题 T22-05。
struct StreamSweep {
    int jumps = 0;
    size_t updates = 0;
    int64_t lastUpto = -1, utt = -1, uttUpto = 0;
    void take(const StreamUpdate &u)
    {
        CHECK(u.fault.empty());
        ++updates;
        if (lastUpto >= 0 && u.begin16k != lastUpto && u.utt != utt) {
            CHECK(u.begin16k - lastUpto > 40000);   // 跳到「现在」：越过的积压 > 3 s − 0.5 s
            ++jumps;
        }
        const int64_t from = u.utt == utt ? uttUpto : u.begin16k;
        CHECK(u.upto16k >= from && u.upto16k - from <= 48000 + 16000);
        utt = u.utt;
        uttUpto = u.upto16k;
        lastUpto = std::max(lastUpto, u.upto16k);
    }
    void take(const Messages &seen) { for (const auto &u : streams(seen)) take(u); }
};

TEST(host_stream_fake_rtf_sweep)
{
    // 快（rtf 0.5）：逐步喂 400 ms，等宿主报告追平后再喂，积压永远不到 3 s → 不得跳跃，每一步都被识别到。
    {
        Fixture f;
        load(f.host, request("streamRtf=0.5"));
        f.host.openJob(f.path, 0, 0);
        StreamSweep sweep;
        for (int step = 0; step < 8; ++step) {
            f.audio(400);
            const auto until = HostSession::nowMs() + 8000;
            while (sweep.lastUpto < f.wav.writtenSamples() && HostSession::nowMs() < until) {
                Messages seen;
                collect(f.host, 100, seen);
                sweep.take(seen);
            }
            CHECK(sweep.lastUpto == f.wav.writtenSamples());
        }
        CHECK(sweep.jumps == 0);
        f.close();
    }
    // 慢（rtf 1.5）：按挂钟补齐式实时喂音频（测试线程被饿住后一次补上），宿主解码耗时 ≥ 1.5 × 音频，积压必然越过 3 s，
    // 只能跳到现在，不发 fault、不卡死。正常机器约 4 s 内跳跃；负载下 fake 的 wait 只会更长，积压更快越线。
    {
        Fixture f;
        load(f.host, request("streamRtf=1.5"));
        f.wav.appendSpeechMs(2000); f.wav.flush();
        const int64_t start = HostSession::nowMs();
        const int64_t startSamples = f.wav.writtenSamples();
        f.host.openJob(f.path, 0, startSamples);
        StreamSweep sweep;
        while (sweep.jumps == 0 && HostSession::nowMs() - start < 40000) {
            const int64_t behindMs = (startSamples + (HostSession::nowMs() - start) * 16 - f.wav.writtenSamples()) / 16;
            if (behindMs >= 100) f.audio(static_cast<int>(behindMs / 100 * 100));
            Messages seen;
            collect(f.host, 100, seen);
            sweep.take(seen);
        }
        CHECK(sweep.jumps > 0);
        // 跳跃之后通道照常工作：新句继续出结果。
        const int64_t jumpedTo = sweep.lastUpto;
        const auto until = HostSession::nowMs() + 15000;
        while (sweep.lastUpto <= jumpedTo && HostSession::nowMs() < until) {
            f.audio(100);
            Messages seen;
            collect(f.host, 100, seen);
            sweep.take(seen);
        }
        CHECK(sweep.lastUpto > jumpedTo);
        f.close();
    }
}

TEST(host_stream_cancel_before_live_open)
{
    Fixture f;
    load(f.host, request());
    f.host.openJob(f.path, 0, 0, 1, false);
    f.host.send(proto::Cancel{1});
    proto::Message m;
    CHECK(f.host.waitFor("cancelled", m, 4000));
    f.wav.appendSpeechMs(500); f.wav.flush();
    f.host.openJob(f.path, 0, f.wav.writtenSamples(), 2);
    CHECK(f.host.waitFor("stream", m, 4000));
    const auto &update = std::get<proto::StreamMsg>(m).seg;
    CHECK(update.job == 2 && !update.text.empty() && update.fault.empty());
    f.close();
}

TEST(host_stream_crash_at)
{
    Fixture f;
    load(f.host, request("streamCrashAt=0"));
    f.wav.appendSpeechMs(500); f.wav.flush();
    f.host.openJob(f.path, 0, f.wav.writtenSamples());
    const auto e = f.host.proc.waitForExit(4000);
    CHECK(!e.timedOut && e.signaled);
#ifdef _WIN32
    CHECK(static_cast<unsigned>(e.code) == 0xC0000005u);
#else
    CHECK(e.code == SIGSEGV);
#endif
}

TEST(host_stream_load_without_stream_baseline)
{
    // 固定 625eb7e 的宿主运行时作为第二个可执行文件；两者使用同样的合成音频和命令。
    // 每条原始输出都过旧编解码器，只允许 hello 多 features。时钟/RSS/诊断调度本来
    // 就不确定，业务序列另比较：仅将 loadMs/decodeMs 归零，不改任何文本/区间/序号。
    Fixture f;
    f.wav.appendSpeechMs(1000); f.wav.flush();
    auto run = [&](const std::string &exe, bool current) {
        HostSession s;
        CHECK(s.proc.spawn(exe, {"--engine=fake"}, {{"SUBREC_ASR_TEST_HOOKS", "1"}}));
        std::vector<std::string> trace;
        auto readUntil = [&](const std::string &type) {
            const auto deadline = HostSession::nowMs() + 4000;
            bool found = false;
            while (!found && HostSession::nowMs() < deadline) {
                std::string line;
                CHECK(s.proc.readLine(line, 4000));
                Status st;
                auto old = proto_legacy::decode(line, &st);
                auto msg = proto::decode(line, &st);
                CHECK(old && msg);
                const std::string name = proto::typeName(*msg);
                CHECK(name != "stream");
                if (name == "hello") {
                    auto hello = std::get<proto::Hello>(*msg);
                    CHECK(hello.features == (current ? std::vector<std::string>{"stream"} : std::vector<std::string>{}));
                    hello.features.clear();
                    CHECK(proto::encode(hello) == proto_legacy::encode(*old));
                    *msg = hello;
                } else CHECK(line == proto_legacy::encode(*old));
                if (auto *loaded = std::get_if<proto::Loaded>(&*msg)) {
                    CHECK(!loaded->streamLoadMs && loaded->streamFallbackReason.empty());
                    loaded->loadMs = 0;
                }
                if (auto *final = std::get_if<proto::FinalMsg>(&*msg)) final->seg.decodeMs = 0;
                if (auto *progress = std::get_if<proto::Progress>(&*msg)) progress->decodeMsTotal = 0;
                if (name != "hb" && name != "log") trace.push_back(proto::encode(*msg));
                found = name == type;
            }
            CHECK(found);
        };
        s.send(proto::Hello{}); readUntil("hello");
        auto ld = request(); ld.request.stream.reset(); s.send(ld); readUntil("loaded");
        s.openJob(f.path, 0, 0);
        s.appendCommitted(f.wav.writtenSamples()); readUntil("partial");
        s.setPartialLevel(0);
        s.send(proto::Pause{1}); s.send(proto::Resume{1});
        s.spliceAt(f.wav.writtenSamples()); readUntil("progress");
        s.finishJob(f.wav.writtenSamples()); readUntil("done");
        s.quit();
        CHECK(s.proc.waitForExit(4000).code == 0);
        return trace;
    };
    const auto old = run(SUBREC_ASR_BASELINE_EXE, false);
    const auto current = run(asrExe(), true);
    CHECK(old == current);
    f.close();
}

namespace {
int64_t diagField(const std::string &line, const std::string &name)
{
    const auto key = " " + name + "=";
    const auto at = line.find(key);
    CHECK_MSG(at != std::string::npos, line);
    return std::stoll(line.substr(at + key.size()));
}

struct StreamTrace {
    std::vector<std::string> jumps, slowSteps, summaries, caps;
    std::vector<StreamUpdate> updates;
    size_t firstUpdateAfterJump = 0;
    int finalCount = 0;
    bool done = false, cancelled = false;

    void poll(HostSession &host, int waitMs = 100)
    {
        CHECK(!host.proc.isEof());
        Messages batch;
        collect(host, waitMs, batch);
        for (const auto &message : batch) {
            if (const auto *log = std::get_if<proto::Log>(&message)) {
                const auto &line = log->text;
                if (line.find(" stream jump ") != std::string::npos) {
                    jumps.push_back(line);
                    firstUpdateAfterJump = updates.size();
                } else if (line.find(" stream slowStep ") != std::string::npos) slowSteps.push_back(line);
                else if (line.find(" stream capped") != std::string::npos) caps.push_back(line);
                else if (line.find(" stream summary ") != std::string::npos) {
                    std::printf("  %s\n", line.c_str());
                    CHECK(finalCount == 0);
                    CHECK(diagField(line, "seq") == static_cast<int64_t>(summaries.size()) + 1);
                    const auto final = diagField(line, "final");
                    CHECK(final == 0 || final == 1);
                    if (final) ++finalCount;
                    summaries.push_back(line);
                } else continue;
                CHECK(line.find("[SubDiag:host] monoMs=") == 0);
                CHECK(diagField(line, "job") == static_cast<int64_t>(host.job));
            } else if (const auto *stream = std::get_if<proto::StreamMsg>(&message)) {
                if (!stream->seg.fault.empty()) CHECK(finalCount == 1);
                updates.push_back(stream->seg);
            } else if (std::holds_alternative<proto::Done>(message)) done = true;
            else if (std::holds_alternative<proto::Cancelled>(message)) cancelled = true;
        }
    }

    void close(Fixture &fixture)
    {
        fixture.close();
        while (!fixture.host.proc.isEof()) poll(fixture.host);
    }

    void feedUntilPeriodic(Fixture &fixture, size_t count)
    {
        while (summaries.size() < count) {
            fixture.audio(400);
            while (updates.empty() || updates.back().upto16k < fixture.wav.writtenSamples()) poll(fixture.host);
            CHECK(updates.back().upto16k == fixture.wav.writtenSamples());
            CHECK(finalCount == 0);
        }
    }

    const std::string &finishAndClose(Fixture &fixture)
    {
        fixture.host.finishJob(fixture.wav.writtenSamples());
        while (!done || updates.empty() || !updates.back().endpoint) poll(fixture.host);
        close(fixture);
        CHECK(finalCount == 1);
        CHECK(diagField(summaries.back(), "final") == 1);
        CHECK(diagField(summaries.back(), "seq") == static_cast<int64_t>(summaries.size()));
        return summaries.back();
    }

    void finish(Fixture &fixture)
    {
        const auto &summary = finishAndClose(fixture);
        CHECK(diagField(summary, "jumps") == static_cast<int64_t>(jumps.size()));
        CHECK(diagField(summary, "slowSteps") == static_cast<int64_t>(slowSteps.size()));
        int64_t skippedMs = 0, maxSlowMs = 0;
        double decodeMs = 0;
        for (const auto &jump : jumps) skippedMs += diagField(jump, "skippedMs");
        for (const auto &step : slowSteps) {
            const auto duration = diagField(step, "ms");
            CHECK(duration >= 1000);
            maxSlowMs = std::max(maxSlowMs, duration);
        }
        for (const auto &update : updates) {
            CHECK(update.fault.empty());
            decodeMs += update.decodeMs;
        }
        CHECK(updates.back().upto16k == fixture.wav.writtenSamples());
        CHECK(diagField(summary, "skippedMs") == skippedMs);
        CHECK(diagField(summary, "audioMs") == fixture.wav.writtenSamples() / 16 - skippedMs);
        CHECK(diagField(summary, "decodeMsTotal") == std::llround(decodeMs));
        if (!slowSteps.empty()) CHECK(diagField(summary, "maxStepMs") == maxSlowMs);
    }
};
}

TEST(host_stream_diag_jump)
{
    Fixture fixture;
    load(fixture.host, request("streamRtf=1.5"));
    fixture.wav.appendSpeechMs(2000);
    fixture.wav.flush();
    const auto startSamples = fixture.wav.writtenSamples();
    const auto startMs = HostSession::nowMs();
    fixture.host.openJob(fixture.path, 0, startSamples);
    StreamTrace trace;
    while (trace.updates.empty() || trace.updates.back().utt == 0) {
        const auto behindMs = HostSession::nowMs() - startMs - (fixture.wav.writtenSamples() - startSamples) / 16;
        if (behindMs >= 100) fixture.audio(static_cast<int>(behindMs / 100 * 100));
        trace.poll(fixture.host);
    }
    trace.finish(fixture);
    CHECK(!trace.jumps.empty());
    for (const auto &jump : trace.jumps) {
        const auto from = diagField(jump, "fromPos");
        const auto to = diagField(jump, "toPos");
        CHECK(to - from > 40000 && to == diagField(jump, "committed") - 8000);
        CHECK(diagField(jump, "skippedMs") == (to - from) / 16);
    }
    const auto &last = trace.jumps.back();
    CHECK(trace.firstUpdateAfterJump < trace.updates.size());
    const auto &next = trace.updates[trace.firstUpdateAfterJump];
    CHECK(next.utt == diagField(last, "utt"));
    CHECK(next.begin16k == diagField(last, "toPos"));
}

TEST(host_stream_diag_lockstep)
{
    Fixture fixture;
    load(fixture.host, request("streamRtf=0.5"));
    fixture.host.openJob(fixture.path, 0, 0);
    StreamTrace trace;
    for (int step = 0; step < 8; ++step) {
        if (step == 2) fixture.host.spliceAt(fixture.wav.writtenSamples());
        if (step == 5) {
            fixture.host.send(proto::Pause{1});
            while (!trace.updates.back().endpoint) trace.poll(fixture.host);
            fixture.host.send(proto::Resume{1});
        }
        fixture.audio(400);
        while (trace.updates.empty() || trace.updates.back().upto16k < fixture.wav.writtenSamples())
            trace.poll(fixture.host);
        CHECK(trace.updates.back().upto16k == fixture.wav.writtenSamples());
    }
    trace.finish(fixture);
    CHECK(trace.jumps.empty());
}

TEST(host_stream_diag_slow_step)
{
    Fixture fixture;
    load(fixture.host, request("streamRtf=3.0"));
    fixture.host.openJob(fixture.path, 0, 0);
    fixture.audio(1000);
    StreamTrace trace;
    trace.finish(fixture);
    CHECK(std::any_of(trace.slowSteps.begin(), trace.slowSteps.end(), [](const std::string &step) {
        return diagField(step, "fromPos") == 0 && diagField(step, "toPos") == 16000
            && diagField(step, "readMs") == 1000 && diagField(step, "utt") == 0 && diagField(step, "events") == 1;
    }));
}

TEST(host_stream_diag_summary)
{
    {
        Fixture fixture;
        load(fixture.host, request());
        fixture.host.openJob(fixture.path, 0, 0);
        fixture.host.send(proto::Cancel{1});
        StreamTrace trace;
        while (!trace.cancelled) trace.poll(fixture.host);
        trace.close(fixture);
        CHECK(trace.finalCount == 1 && diagField(trace.summaries.back(), "audioMs") == 0);
    }
    {
        Fixture fixture;
        load(fixture.host, request("streamThrow=0"));
        fixture.host.openJob(fixture.path, 0, 0);
        fixture.audio(500);
        StreamTrace trace;
        while (trace.updates.empty() || trace.updates.back().fault.empty()) trace.poll(fixture.host);
        trace.close(fixture);
        CHECK(trace.finalCount == 1);
    }
    {
        Fixture fixture;
        auto config = request();
        config.request.stream.reset();
        load(fixture.host, config);
        fixture.host.openJob(fixture.path, 0, 0);
        fixture.audio(1000);
        fixture.host.finishJob(fixture.wav.writtenSamples());
        StreamTrace trace;
        while (!trace.done) trace.poll(fixture.host);
        trace.close(fixture);
        CHECK(trace.jumps.empty() && trace.slowSteps.empty() && trace.summaries.empty());
        CHECK(trace.caps.empty());
    }
}

TEST(host_stream_diag_summary_periodic)
{
    Fixture fixture;
    load(fixture.host, request("streamRtf=0.5"));
    fixture.host.openJob(fixture.path, 0, 0);
    StreamTrace trace;
    trace.feedUntilPeriodic(fixture, 2);
    trace.poll(fixture.host);
    trace.finish(fixture);
    CHECK(trace.summaries.size() >= 3);
    int64_t elapsed = 0;
    for (size_t index = 0; index < trace.summaries.size(); ++index) {
        const auto &line = trace.summaries[index];
        const auto current = diagField(line, "elapsedMs");
        CHECK(current > elapsed);
        if (!diagField(line, "final")) CHECK(current - elapsed >= 5000);
        elapsed = current;
        if (index > 0) {
            for (const auto *key : {"jumps", "skippedMs", "slowSteps", "maxStepMs", "decodeMsTotal", "audioMs"})
                CHECK(diagField(line, key) >= diagField(trace.summaries[index - 1], key));
        }
    }
}

TEST(host_stream_diag_summary_killed)
{
    Fixture fixture;
    load(fixture.host, request("streamRtf=0.5"));
    fixture.host.openJob(fixture.path, 0, 0);
    StreamTrace trace;
    trace.feedUntilPeriodic(fixture, 1);
    fixture.host.proc.kill();
    trace.poll(fixture.host);
    CHECK(trace.finalCount == 0);
    CHECK(diagField(trace.summaries.back(), "audioMs") > 0);
}

TEST(host_stream_diag_cap)
{
    Fixture fixture;
    load(fixture.host, request("streamRtf=0"));
    fixture.host.openJob(fixture.path, 0, 0);
    StreamTrace trace;
    while (trace.caps.empty()) {
        const auto previous = trace.jumps.size();
        fixture.audio(3200, false);
        while (trace.jumps.size() == previous && trace.caps.empty()) trace.poll(fixture.host, 5);
    }
    CHECK(trace.jumps.size() + trace.slowSteps.size() == 600);
    const auto cappedJumps = diagField(trace.caps.front(), "jumps");
    const auto cappedSlowSteps = diagField(trace.caps.front(), "slowSteps");
    CHECK(cappedJumps + cappedSlowSteps == 601);
    fixture.audio(3200, false);
    const auto &summary = trace.finishAndClose(fixture);
    CHECK(trace.caps.size() == 1);
    CHECK(trace.jumps.size() + trace.slowSteps.size() == 600);
    CHECK(diagField(summary, "jumps") > cappedJumps);
    CHECK(diagField(summary, "slowSteps") >= cappedSlowSteps);
    CHECK(diagField(summary, "skippedMs") + diagField(summary, "audioMs") == fixture.wav.writtenSamples() / 16);
}
