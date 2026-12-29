// T14 / WP-3.1 协议追加（A1–A4）单测：
// (a) 新字段缺省时编码与 89902bd 旧消息逐字节一致（硬编码基线字节 + 旧编码器重编码比对）；
// (b) 旧解码器（legacy/asr_protocol_89902bd，即 T14 之前的实现）忽略新字段，遇 type "stream" 按未知 type 忽略；
// (c) StreamMsg / StreamRequest / hello.features / loaded 新字段的往返，fault 透传。

#include "test_framework.h"

#include "legacy/asr_protocol_89902bd.h"
#include "subtitle/legacy/asr_protocol.h"

#include <cmath>
#include <filesystem>
#include <string>

using namespace subtitle;
using namespace subtitle::proto;
namespace legacy = subtitle::proto_legacy;

namespace {

// 旧实现解码新实现的输出再重新编码：新字段缺省时，结果必须与原行逐字节相同。
std::string legacyReencode(const std::string &line)
{
    Status st;
    auto m = legacy::decode(line, &st);
    CHECK_MSG(m.has_value(), "legacy decode failed: " + st.message + " line=" + line);
    return legacy::encode(*m);
}

void expectByteIdentical(const Message &m, const char *what)
{
    const std::string line = encode(m);
    CHECK_MSG(line == legacyReencode(line), std::string(what) + ": " + line);
}

Message roundtrip(const Message &m)
{
    const std::string line = encode(m);
    Status st;
    auto out = decode(line, &st);
    CHECK_MSG(out.has_value(), "decode failed: " + st.message + " line=" + line);
    return *out;
}

// 以下期望字节由 89902bd 的 encode 生成（T14-build/golden/golden.cpp），构造方式与生成程序一致。
const char *kGoldenHelloReply =
    R"({"type":"hello","protocol":2,"role":"live","version":"0.9.0","backends":["cpu"]})";
const char *kGoldenHelloGreet = R"({"type":"hello","protocol":2,"role":"live"})";
const char *kGoldenLoad =
    R"({"type":"load","request":{"engineId":"sherpa-onnx","modelId":"sense-voice","modelDir":"C:/m/sv",)"
    R"("language":"zh","threads":1,"backend":"auto","vad":{"threshold":0.5,"minSpeechMs":250,"minSilenceMs":500,)"
    R"("speechPadMs":150,"maxSegmentMs":15000},"initialPrompt":""},"live":{"partialIntervalMs":1000,)"
    R"("maxSegmentMs":10000,"endpointSilenceMs":500,"appendThrottleMs":200,"partFlushIntervalMs":10000,)"
    R"("threadsWhileRecording":1,"agreementN":2,"confirmGuardMs":300,"writeConfirmedToPart":false,)"
    R"("provisionalMinSegmentMs":3000,"revisableCues":2}})";
const char *kGoldenLoaded = R"({"type":"loaded","backend":"cpu","loadMs":1234})";
const char *kGoldenLoadedFallback =
    R"({"type":"loaded","backend":"cpu","loadMs":5,"fallbackReason":"vulkan unavailable"})";

Load goldenLoad()
{
    Load ld;
    ld.request.engineId = "sherpa-onnx";
    ld.request.modelId = "sense-voice";
    ld.request.modelDir = std::filesystem::u8path("C:/m/sv");
    return ld;
}

StreamRequest sampleStreamRequest()
{
    StreamRequest q;
    q.engineId = "sherpa-onnx";
    q.modelId = "streaming-zipformer-ctc-zh";
    q.modelDir = std::filesystem::u8path("C:/模型/stream");
    q.kind = "zipformer2-ctc";
    q.threads = 1;
    q.endpoint.rule1SilenceMs = 2000;
    q.endpoint.rule2SilenceMs = 600;
    q.endpoint.rule3MaxMs = 12000;
    return q;
}

} // namespace

TEST(proto_stream_default_fields_byte_identical)
{
    Hello reply;
    reply.version = "0.9.0";
    reply.backends = {"cpu"};
    CHECK(reply.features.empty());
    CHECK(encode(Message{reply}) == kGoldenHelloReply);

    Hello greet;
    greet.role = kRoleLive;
    CHECK(encode(Message{greet}) == kGoldenHelloGreet);

    const Load ld = goldenLoad();
    CHECK(!ld.request.stream.has_value());
    CHECK(encode(Message{ld}) == kGoldenLoad);

    Loaded loaded{"cpu", 1234, ""};
    CHECK(!loaded.streamLoadMs && loaded.streamFallbackReason.empty());
    CHECK(encode(Message{loaded}) == kGoldenLoaded);
    CHECK(encode(Message{Loaded{"cpu", 5, "vulkan unavailable"}}) == kGoldenLoadedFallback);

    // 旧编码器对同一结构的编码（新字段对它不可见）与新编码器逐字节相同。
    CHECK(legacyReencode(kGoldenLoad) == kGoldenLoad);
    CHECK(legacyReencode(kGoldenHelloReply) == kGoldenHelloReply);
}

TEST(proto_stream_all_old_messages_byte_identical)
{
    // 每一种既有消息填满字段后编码，旧实现解码再编码必须逐字节相同（既有格式未被改动）。
    Hello h;
    h.version = "1.2.3";
    h.backends = {"cpu", "vulkan"};
    h.gpus = {Hello::Gpu{"RTX", 8192, "vulkan"}};
    expectByteIdentical(Message{h}, "hello");
    Load ld = goldenLoad();
    ld.request.backend = Backend::Vulkan;
    ld.request.initialPrompt = "热词";
    ld.live.partialIntervalMs = 600;
    ld.fakeOptions = "rtf=0.1";
    expectByteIdentical(Message{ld}, "load");
    expectByteIdentical(Message{Open{7, "C:/中文/spool.wav", 160, 32000, true}}, "open");
    expectByteIdentical(Message{Append{7, 48000}}, "append");
    expectByteIdentical(Message{Splice{7, 16000}}, "splice");
    expectByteIdentical(Message{SetLevel{7, 1, 2, 0}}, "setLevel");
    expectByteIdentical(Message{Pause{7}}, "pause");
    expectByteIdentical(Message{Resume{7}}, "resume");
    expectByteIdentical(Message{Finish{7, 96000}}, "finish");
    expectByteIdentical(Message{Cancel{7}}, "cancel");
    expectByteIdentical(Message{Quit{}}, "quit");
    Refine rf;
    rf.jobId = 7;
    rf.spoolPath = "s.wav";
    rf.segments = {{1, 0, 16000}};
    rf.prompt = "p";
    expectByteIdentical(Message{rf}, "refine");
    expectByteIdentical(Message{Loaded{"cpu", 42, "gpu fallback"}}, "loaded");
    expectByteIdentical(Message{Heartbeat{3, "decoding", 120}}, "hb");
    expectByteIdentical(Message{Busy{7, "partial", 0, 16000}}, "busy");
    PartialMsg pm;
    pm.seg.job = 7;
    pm.seg.id = 2;
    pm.seg.begin16k = 0;
    pm.seg.upto16k = 16000;
    pm.seg.text = "你好";
    pm.seg.tokens = {{0, 400, "你", -1.f}, {400, 800, "好", -1.f}};
    pm.seg.seq = 3;
    expectByteIdentical(Message{pm}, "partial");
    FinalMsg fm;
    fm.seg.job = 7;
    fm.seg.id = 2;
    fm.seg.end16k = 16000;
    fm.seg.text = "你好";
    fm.seg.words = {{0, 400, "你", 0.5f}};
    fm.seg.decodeMs = 12.5f;
    fm.seg.modelId = "sense-voice";
    expectByteIdentical(Message{fm}, "final");
    expectByteIdentical(Message{Progress{7, 16000, 33.25}}, "progress");
    expectByteIdentical(Message{Done{7}}, "done");
    expectByteIdentical(Message{Cancelled{7}}, "cancelled");
    expectByteIdentical(Message{Error{7, 303, "x"}}, "error");
    expectByteIdentical(Message{Log{"info", "t"}}, "log");
    // 既有备选在 variant 中的位置不变；StreamMsg 追加在末尾。
    CHECK(Message{Log{}}.index() == legacy::Message{legacy::Log{}}.index());
    CHECK(Message{StreamMsg{}}.index() == std::variant_size_v<legacy::Message>);
}

TEST(proto_stream_legacy_decoder_ignores_new_fields)
{
    // 新宿主 → 旧主进程：hello.features、loaded.streamLoadMs / streamFallbackReason。
    Hello h;
    h.version = "2.0";
    h.backends = {"cpu"};
    h.features = {"stream", "future-feature"};
    Status st;
    auto lh = legacy::decode(encode(Message{h}), &st);
    CHECK_MSG(lh.has_value(), st.message);
    auto *rh = std::get_if<legacy::Hello>(&*lh);
    CHECK(rh && rh->protocol == 2 && rh->version == "2.0" && rh->backends.size() == 1);

    Loaded loaded{"cpu", 800, ""};
    loaded.streamLoadMs = 0;
    loaded.streamFallbackReason = "kind";
    auto ll = legacy::decode(encode(Message{loaded}), &st);
    CHECK_MSG(ll.has_value(), st.message);
    auto *rl = std::get_if<legacy::Loaded>(&*ll);
    CHECK(rl && rl->backend == "cpu" && rl->loadMs == 800 && rl->fallbackReason.empty());

    // 新主进程 → 旧宿主：load.request.stream。
    Load ld = goldenLoad();
    ld.request.stream = sampleStreamRequest();
    const std::string line = encode(Message{ld});
    CHECK(line.find("\"stream\":{") != std::string::npos);
    auto lo = legacy::decode(line, &st);
    CHECK_MSG(lo.has_value(), st.message);
    auto *rload = std::get_if<legacy::Load>(&*lo);
    CHECK(rload && rload->request.engineId == "sherpa-onnx" && rload->request.modelId == "sense-voice");
    CHECK(!rload->request.stream.has_value());   // 旧解码器不认识 stream → 保持缺省 = 不启用
    // 旧实现再编码得到的就是不带 stream 的旧消息。
    CHECK(legacy::encode(*lo) == kGoldenLoad);
}

TEST(proto_stream_legacy_decoder_ignores_stream_type)
{
    StreamMsg sm;
    sm.seg.job = 7;
    sm.seg.utt = 1;
    sm.seg.text = "今天";
    Status st;
    auto m = legacy::decode(encode(Message{sm}), &st);
    CHECK(!m.has_value());
    CHECK_MSG(st.code == ErrorCode::NotSupported, st.message);   // 未知 type：记日志后忽略，不是协议错误
}

TEST(proto_stream_new_decoder_ignores_unknown_fields)
{
    Status st;
    auto m = decode(R"({"type":"stream","jobId":7,"utt":0,"b16k":0,"upto16k":1600,"text":"a",)"
                    R"("future":{"x":[1]},"tokens":[{"t":"a","b":0,"e":100,"extra":1}]})", &st);
    CHECK_MSG(m.has_value(), st.message);
    auto *s = std::get_if<StreamMsg>(&*m);
    CHECK(s && s->seg.text == "a" && s->seg.tokens.size() == 1 && !s->seg.endpoint && s->seg.fault.empty());

    auto l = decode(R"({"type":"load","request":{"engineId":"fake","stream":{"engineId":"fake","later":true,)"
                    R"("endpoint":{"rule2SilenceMs":700,"rule9":1}}}})", &st);
    CHECK_MSG(l.has_value(), st.message);
    auto *ld = std::get_if<Load>(&*l);
    CHECK(ld && ld->request.stream && ld->request.stream->engineId == "fake");
    const StreamRequest defaults;
    CHECK(ld->request.stream->endpoint.rule2SilenceMs == 700
          && ld->request.stream->endpoint.rule1SilenceMs == defaults.endpoint.rule1SilenceMs
          && ld->request.stream->endpoint.rule3MaxMs == defaults.endpoint.rule3MaxMs
          && ld->request.stream->threads == 1 && ld->request.stream->kind.empty());

    auto h = decode(R"({"type":"hello","protocol":2,"features":["stream"],"futureList":[{}]})", &st);
    CHECK_MSG(h.has_value(), st.message);
    CHECK(std::get_if<Hello>(&*h)->features == std::vector<std::string>{"stream"});

    // 新解码器读旧消息：新字段取缺省。
    auto old = decode(kGoldenLoaded, &st);
    CHECK(old.has_value());
    auto *lo = std::get_if<Loaded>(&*old);
    CHECK(lo && !lo->streamLoadMs && lo->streamFallbackReason.empty());
    auto oldLoad = decode(kGoldenLoad, &st);
    CHECK(oldLoad.has_value() && !std::get_if<Load>(&*oldLoad)->request.stream);
    auto oldHello = decode(kGoldenHelloReply, &st);
    CHECK(oldHello.has_value() && std::get_if<Hello>(&*oldHello)->features.empty());
}

TEST(proto_stream_roundtrip_stream_msg_fault)
{
    StreamMsg sm;
    sm.seg.job = 7;
    sm.seg.utt = 3;
    sm.seg.begin16k = 16000;
    sm.seg.upto16k = 40000;
    sm.seg.text = "今天天气";
    sm.seg.tokens = {{1000, 1200, "今", 0.9f}, {1200, 1400, "天", -1.f}};
    sm.seg.endpoint = true;
    sm.seg.decodeMs = 4.5f;
    Message m = roundtrip(Message{sm});
    CHECK(std::string(typeName(m)) == "stream");
    auto *r = std::get_if<StreamMsg>(&m);
    CHECK(r);
    const StreamUpdate &s = r->seg;
    CHECK(s.job == 7 && s.utt == 3 && s.begin16k == 16000 && s.upto16k == 40000);
    CHECK(s.text == "今天天气" && s.endpoint && std::fabs(s.decodeMs - 4.5f) < 1e-3f && s.fault.empty());
    CHECK(s.tokens.size() == 2 && s.tokens[0].text == "今" && s.tokens[0].beginMs == 1000
          && s.tokens[1].endMs == 1400);
    CHECK(s.tokens[0].prob < 0);   // stream 的 tokens 不传 p（与 partial 相同）
    CHECK(encode(Message{sm}).find("\"fault\"") == std::string::npos);   // 空 fault 不编码

    StreamMsg fault;
    fault.seg.job = 7;
    fault.seg.utt = 4;
    fault.seg.begin16k = fault.seg.upto16k = 40000;
    fault.seg.fault = "engine exception: \"bad\"";
    Message mf = roundtrip(Message{fault});
    auto *rf = std::get_if<StreamMsg>(&mf);
    CHECK(rf && rf->seg.fault == fault.seg.fault && rf->seg.utt == 4 && rf->seg.text.empty());

    // 宿主可能省略的可选字段。
    Status st;
    auto minimal = decode(R"({"type":"stream","jobId":1,"utt":0,"b16k":0,"upto16k":0})", &st);
    CHECK_MSG(minimal.has_value(), st.message);
    const StreamUpdate &d = std::get_if<StreamMsg>(&*minimal)->seg;
    CHECK(d.text.empty() && d.tokens.empty() && !d.endpoint && d.decodeMs == 0.f && d.fault.empty());

    CHECK(acceptedByRole(Message{StreamMsg{}}, kRoleLive));
    CHECK(!acceptedByRole(Message{StreamMsg{}}, kRoleRefine));
}

TEST(proto_stream_roundtrip_load_hello_loaded)
{
    Load ld = goldenLoad();
    ld.request.stream = sampleStreamRequest();
    Message m = roundtrip(Message{ld});
    auto *r = std::get_if<Load>(&m);
    CHECK(r && r->request.stream);
    const StreamRequest &q = *r->request.stream;
    CHECK(q.engineId == "sherpa-onnx" && q.modelId == "streaming-zipformer-ctc-zh" && q.kind == "zipformer2-ctc");
    CHECK(q.modelDir.u8string() == std::filesystem::u8path("C:/模型/stream").u8string() && q.threads == 1);
    CHECK(q.endpoint.rule1SilenceMs == 2000 && q.endpoint.rule2SilenceMs == 600 && q.endpoint.rule3MaxMs == 12000);
    CHECK(r->request.modelId == "sense-voice");   // 定稿模型字段不受影响
    // 只追加在 request 末尾：stream 段之前与旧消息逐字节相同。
    const std::string line = encode(Message{ld});
    const auto at = line.find(",\"stream\":{");
    CHECK(at != std::string::npos);
    CHECK(line.compare(0, at, std::string(kGoldenLoad), 0, at) == 0);

    Hello h;
    h.version = "2.0";
    h.features = {"stream"};
    Message mh = roundtrip(Message{h});
    CHECK(std::get_if<Hello>(&mh)->features == std::vector<std::string>{"stream"});

    Loaded ok{"cpu", 900, ""};
    ok.streamLoadMs = 0;   // 0 ms 也是「加载成功」，必须与「未请求」区分
    Message mo = roundtrip(Message{ok});
    auto *ro = std::get_if<Loaded>(&mo);
    CHECK(ro && ro->streamLoadMs && *ro->streamLoadMs == 0 && ro->streamFallbackReason.empty());

    Loaded fb{"cpu", 900, ""};
    fb.streamFallbackReason = "load";
    Message mfb = roundtrip(Message{fb});
    auto *rfb = std::get_if<Loaded>(&mfb);
    CHECK(rfb && !rfb->streamLoadMs && rfb->streamFallbackReason == "load");
}

TEST(proto_stream_decode_errors)
{
    struct Case {
        std::string json;
        std::string what;
    };
    const Case cases[] = {
        {R"({"type":"stream","utt":0,"b16k":0,"upto16k":0})", "stream.jobId"},
        {R"({"type":"stream","jobId":1,"b16k":0,"upto16k":0})", "stream.utt"},
        {R"({"type":"stream","jobId":1,"utt":0,"upto16k":0})", "stream.b16k"},
        {R"({"type":"stream","jobId":1,"utt":0,"b16k":0})", "stream.upto16k"},
        {R"({"type":"stream","jobId":1,"utt":0,"b16k":0,"upto16k":0,"endpoint":"yes"})", "endpoint string"},
        {R"({"type":"stream","jobId":1,"utt":0,"b16k":0,"upto16k":0,"tokens":"x"})", "tokens not array"},
        {R"({"type":"stream","jobId":1,"utt":0,"b16k":0,"upto16k":0,"fault":1})", "fault number"},
        {R"({"type":"hello","protocol":2,"features":"stream"})", "features not array"},
        {R"({"type":"hello","protocol":2,"features":[1]})", "features entry"},
        {R"({"type":"loaded","backend":"cpu","loadMs":1,"streamLoadMs":"1"})", "streamLoadMs string"},
        {R"({"type":"loaded","backend":"cpu","loadMs":1,"streamFallbackReason":2})", "streamFallbackReason"},
        {R"({"type":"load","request":{"engineId":"fake","stream":1}})", "stream not object"},
        {R"({"type":"load","request":{"engineId":"fake","stream":{}}})", "stream.engineId"},
        {R"({"type":"load","request":{"engineId":"fake","stream":{"engineId":"f","endpoint":[]}}})",
         "endpoint not object"},
        {R"({"type":"load","request":{"engineId":"fake","stream":{"engineId":"f","threads":1.5}}})",
         "stream.threads fraction"},
    };
    for (const Case &c : cases) {
        Status st;
        auto m = decode(c.json, &st);
        CHECK_MSG(!m.has_value(), c.what);
        CHECK_MSG(st.code == ErrorCode::HostProtocolError, c.what + ": " + st.message);
    }
}
