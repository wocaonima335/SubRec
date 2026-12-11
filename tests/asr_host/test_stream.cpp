// C 包内部流式语义测试，使用可注入时钟与内存 PCM，不依赖真实模型。
#include "test_framework.h"
#include "child_process.h"
#include "engine_fake_stream.h"
#include "stream_channel.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <thread>

using namespace asrhost;
using namespace subtitle;
namespace {
std::unique_ptr<IStreamEngine> fake(std::string options = {}, int maxMs = 20000)
{
    Status st;
    auto engine = createStreamEngine("fake", "", &st);
    CHECK(engine && st.ok());
    asrhost::StreamRequest request;
    request.engineId = "fake";
    request.fakeOptions = std::move(options);
    request.endpoint.rule3MaxMs = maxMs;
    CHECK(engine->load(request, nullptr).ok());
    return engine;
}
struct Rig {
    std::unique_ptr<IStreamEngine> engine;
    int64_t now = 0;
    float amplitude = 0.1f;
    std::vector<std::pair<int64_t, int64_t>> reads;
    StreamChannel channel;
    StreamChannelInput input;
    std::vector<StreamEvent> events;
    Rig(int maxMs = 20000, int64_t resume = 0, int64_t committed = 0)
        : engine(fake({}, maxMs)), channel(*engine, [this](int64_t b, int64_t e, std::vector<float> &pcm) {
              reads.emplace_back(b, e);
              pcm.assign(static_cast<size_t>(e - b), amplitude);
              return Status{};
          }, resume, committed, [this] { return now; }) { input.committed16k = committed; }
    void step(int64_t ms, int64_t committed) {
        now = ms;
        input.committed16k = committed;
        CHECK(channel.step(input, events).ok());
    }
};
} // namespace

TEST(stream_fake_utt_monotonic)
{
    Rig r(500);
    for (int ms = 100; ms <= 2500; ms += 100) r.step(ms, ms * 16);
    int64_t previous = -1, ended = -1;
    int endpoints = 0;
    for (const auto &e : r.events) {
        CHECK(e.utt >= previous && e.utt > ended);
        previous = e.utt;
        if (e.endpoint) { ended = e.utt; ++endpoints; }
    }
    CHECK(endpoints == 5 && r.channel.utterance() == 5);
}

TEST(stream_fake_text_cumulative)
{
    auto e = fake();
    e->begin(16000);
    std::vector<float> pcm(1600, 0.1f);
    std::string previous;
    for (int i = 0; i < 9; ++i) {
        e->accept(pcm.data(), pcm.size());
        e->decodeAvailable();
        const auto r = e->result();
        CHECK(r.text.compare(0, previous.size(), previous) == 0);
        CHECK(r.tokens.size() == static_cast<size_t>((i + 1) / 2));
        previous = r.text;
    }
    e->inputFinished();
    e->decodeAvailable();
    const auto r = e->result();
    CHECK(r.text.compare(0, previous.size(), previous) == 0 && r.tokens.size() == 5);
    CHECK(r.tokens.front().beginMs == 1000 && r.tokens.back().endMs == 1900);
    std::string joined;
    for (const auto &w : r.tokens) joined += w.text;
    CHECK(joined == r.text);
    e->begin(40000);
    CHECK(e->result().text.empty());
}

TEST(stream_throttle_200ms)
{
    Rig r;
    int64_t last = 0;
    for (int ms = 50; ms <= 2000; ms += 50) {
        const auto count = r.events.size();
        r.step(ms, ms * 16);
        if (r.events.size() != count) {
            CHECK(ms - last >= 200);
            CHECK(!r.events.back().endpoint);
            last = ms;
        }
    }
    CHECK(r.events.size() == 10 && r.reads.size() == 20);
    Rig silent;
    silent.amplitude = 0;
    // 将静音端点设远，独立验证 1 s 保活而非端点消息。
    asrhost::StreamRequest request;
    request.endpoint.rule1SilenceMs = 10000;
    CHECK(silent.engine->load(request, nullptr).ok());
    silent.engine->begin(0);
    for (int ms = 100; ms <= 5000; ms += 100) silent.step(ms, ms * 16);
    CHECK(silent.events.size() == 5);
    for (size_t i = 0; i < silent.events.size(); ++i) {
        CHECK(silent.events[i].text.empty() && !silent.events[i].endpoint);
        CHECK(silent.events[i].upto16k == static_cast<int64_t>(i + 1) * 16000);
    }
}

TEST(stream_splice_endpoint)
{
    Rig r;
    r.input.splices = {4000, 4000};
    r.step(200, 3200);
    r.step(250, 4000); // 不足 100 ms，仍读取到 splice 并冲刷尾字。
    CHECK(r.events.back().endpoint && r.events.back().utt == 0);
    CHECK(r.events.back().upto16k == 4000 && r.events.back().tokens.size() == 2);
    CHECK(r.events.back().tokens.back().endMs == 250);
    r.step(450, 7200);
    CHECK(!r.events.back().endpoint && r.events.back().utt == 1 && r.events.back().b16k == 4000);
    CHECK(r.reads.back().first == 4000);
    // finish 的最后 50 ms 不丢弃，也不重复发送最后 endpoint。
    r.input.finishing = true;
    r.input.total16k = 8000;
    r.step(500, 8000);
    CHECK(r.channel.done() && r.events.back().endpoint && r.events.back().upto16k == 8000);
    CHECK(r.events.back().tokens.back().endMs == 500);
    const auto n = r.events.size();
    r.step(600, 8000);
    CHECK(r.events.size() == n);
}

TEST(stream_disabled_no_events)
{
    Rig r;
    r.input.enabled = false;
    r.step(200, 3200);
    CHECK(r.events.empty() && r.reads.empty());
    r.input.enabled = true;
    r.step(400, 6400);
    r.step(600, 9600);
    CHECK(!r.events.empty());
    r.input.enabled = false;
    r.step(650, 10400);
    CHECK(r.events.back().endpoint);
    const auto n = r.events.size(), reads = r.reads.size();
    for (int ms = 700; ms <= 2000; ms += 100) r.step(ms, ms * 16);
    CHECK(r.events.size() == n && r.reads.size() == reads);
    r.input.enabled = true;
    r.step(2200, 35200);
    r.step(2400, 38400);
    CHECK(r.events.back().utt > r.events[n - 1].utt && !r.events.back().endpoint);
    Rig finishing;
    finishing.input.enabled = false;
    finishing.input.finishing = true;
    finishing.input.total16k = 1600;
    finishing.step(100, 1600);
    CHECK(finishing.events.empty() && !finishing.channel.done());
    finishing.input.enabled = true;
    finishing.step(200, 1600);
    CHECK(finishing.channel.done() && finishing.events.back().endpoint);
}

TEST(stream_restart_from_committed_minus_2s)
{
    Rig r(20000, 16000, 160000);
    CHECK(r.channel.position16k() == 128000 && r.channel.utterance() == 0);
    r.step(200, 160000);
    CHECK(r.reads.front().first == 128000 && r.events.front().b16k == 128000);
    Rig recent(20000, 150000, 160000);
    CHECK(recent.channel.position16k() == 150000);
    Rig shortAudio(20000, 0, 1600);
    CHECK(shortAudio.channel.position16k() == 0);
}

TEST(stream_backlog_jump)
{
    Rig r;
    r.step(200, 3200);
    r.step(4000, 64000);
    CHECK(r.channel.position16k() == 56000 && r.channel.utterance() == 1);
    CHECK(r.reads.size() == 1);
    r.step(4200, 67200);
    CHECK(r.reads.back().first == 56000 && r.events.back().b16k == 56000 && r.events.back().utt == 1);
    Rig boundary;
    boundary.step(3000, 48000);
    CHECK(boundary.channel.utterance() == 0 && boundary.reads.front().first == 0);
}

TEST(stream_fake_crash_at)
{
    ChildProcess child;
    CHECK(child.spawn(SUBREC_ASR_STREAM_CHILD, {}, {{"SUBREC_ASR_TEST_HOOKS", "1"}}));
    std::string line;
    CHECK(child.readLine(line, 5000) && line == "first utterance survived");
    const auto exit = child.waitForExit(5000);
    CHECK(!exit.timedOut && exit.signaled);
}

TEST(stream_fake_hang)
{
    auto e = fake("streamHang=0");
    e->begin(0);
    std::promise<void> entered;
    auto blocked = std::async(std::launch::async, [&] { entered.set_value(); e->decodeAvailable(); });
    entered.get_future().wait();
    const auto status = blocked.wait_for(std::chrono::milliseconds(100));
    // 调用方仍能工作并取消；先解除阻塞再断言，失败路径也不会卡住 future 析构。
    e->requestCancel();
    CHECK(blocked.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    blocked.get();
    CHECK(status == std::future_status::timeout);

    auto hanging = fake("streamHang=0");
    StreamChannel channel(*hanging, [](int64_t b, int64_t end, std::vector<float> &pcm) {
        pcm.assign(static_cast<size_t>(end - b), 0.1f); return Status{};
    }, 0, 0);
    StreamChannelInput input;
    input.committed16k = 3200;
    std::vector<StreamEvent> events;
    std::promise<void> started;
    auto worker = std::async(std::launch::async, [&] { started.set_value(); return channel.step(input, events); });
    started.get_future().wait();
    int callerTicks = 0;
    for (int i = 0; i < 5; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        ++callerTicks;
    }
    const auto workerState = worker.wait_for(std::chrono::milliseconds(0));
    channel.requestCancel();
    CHECK(worker.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    CHECK(worker.get().ok());
    CHECK(workerState == std::future_status::timeout && callerTicks == 5 && events.empty());
}

TEST(stream_fake_options_parse)
{
    FakeStreamOptions options;
    CHECK(parseFakeStreamOptions("streamRtf=0.25,streamCrashAt=2,streamHang=3,streamRevise=4,seed=42", options).ok());
    CHECK(options.streamRtf == 0.25 && options.streamCrashAt == 2 && options.streamHang == 3
          && options.streamRevise == 4 && options.seed == 42);
    for (const auto *bad : {"rtf=1", "unknown=1", "streamRtf=nan", "streamRtf=inf", "streamRtf=-1",
                            "streamHang=1.5", "streamCrashAt=-2", "streamRevise=-1", "seed=-1",
                            "seed=4294967296", "streamHang", "streamHang=", ",", "seed=1,"})
        CHECK(parseFakeStreamOptions(bad, options).code == ErrorCode::InvalidArgument);
    Status st;
    CHECK(!createStreamEngine("fake", "unknown=1", &st) && st.code == ErrorCode::InvalidArgument);
    CHECK(!createStreamEngine("unknown", "", &st) && st.code == ErrorCode::EngineUnknown);
    ChildProcess child;
    CHECK(child.spawn(SUBREC_ASR_STREAM_CHILD, {"gate"}, {}, {"SUBREC_ASR_TEST_HOOKS"}));
    const auto exit = child.waitForExit(5000);
    CHECK(!exit.timedOut && !exit.signaled && exit.code == 0);

    auto revised = fake("streamRevise=2,seed=42");
    revised->begin(0);
    std::vector<float> pcm(3200, 0.1f);
    revised->accept(pcm.data(), pcm.size());
    revised->decodeAvailable();
    const auto first = revised->result();
    const auto second = revised->result();
    CHECK(first.text != second.text && second.tokens.back().text == "改");
    CHECK(revised->result().text == first.text);
    auto slow = fake("streamRtf=0.2");
    slow->begin(0);
    const auto start = std::chrono::steady_clock::now();
    slow->accept(pcm.data(), pcm.size());
    slow->decodeAvailable();
    CHECK(std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(35));
}

TEST(stream_fake_silence_endpoint)
{
    auto e = fake();
    e->begin(0);
    std::vector<float> speech(3200, 0.1f), silence(4000, 0.f);
    e->accept(speech.data(), speech.size()); e->decodeAvailable();
    e->accept(silence.data(), silence.size()); e->decodeAvailable();
    CHECK(!e->endpoint());
    e->accept(silence.data(), silence.size()); e->decodeAvailable();
    CHECK(e->endpoint() && e->result().tokens.size() == 1);
}

TEST(stream_load_without_stream_baseline)
{
    // 复用 HEAD 的 live 断言原文：load 不带 stream 时覆盖 final、partial、setLevel。
    // 全量 CI 另运行全部原有宿主用例，本用例不改变其阈值或断言。
    ChildProcess child;
    CHECK(child.spawn(SUBREC_ASR_TEST_EXE, {"live_endpoint_final_and_done", "live_partial_stream_and_seq",
                                          "live_set_level_disables_partial"}));
    const auto exit = child.waitForExit(45000);
    // 嵌套用例失败时保留原始诊断，不改变原有断言与超时。
    if (exit.timedOut || exit.signaled || exit.code != 0) {
        std::string line;
        while (child.readLine(line, 20)) std::printf("  [nested] %s\n", line.c_str());
    }
    CHECK(!exit.timedOut && !exit.signaled && exit.code == 0);
}
