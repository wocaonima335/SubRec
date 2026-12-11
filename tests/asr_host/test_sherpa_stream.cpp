// 仅用假文件与 C API 调用表验证，不加载 ONNX 模型。
#include "test_framework.h"
#include "test_paths.h"
#include "engine_sherpa_stream.h"
#include <chrono>
#include <cmath>
#include <limits>

using namespace asrhost;
using namespace subtitle;
namespace {
struct Files {
    std::filesystem::path dir = std::filesystem::current_path() / std::filesystem::u8path(
        "stream-模型-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Files() { CHECK(std::filesystem::create_directory(dir)); }
    ~Files() { std::error_code ec; std::filesystem::remove_all(dir, ec); }
    void put(const char *name) { CHECK(testpaths::writeFileUtf8((dir / name).u8string(), "fixture")); }
};
struct ApiState {
    std::vector<std::string> calls;
    bool isFinal = false, finished = false, ready = false;
    int recognizerHandle = 0, streamHandle = 0;
};
ApiState *state = nullptr;
SherpaStreamApi recordingApi()
{
    SherpaStreamApi api;
    api.create = [](const SherpaOnnxOnlineRecognizerConfig *) {
        return reinterpret_cast<const SherpaOnnxOnlineRecognizer *>(&state->recognizerHandle);
    };
    api.destroy = [](const SherpaOnnxOnlineRecognizer *) {};
    api.createStream = [](const SherpaOnnxOnlineRecognizer *) {
        state->calls.push_back("begin");
        state->isFinal = state->finished = state->ready = false;
        return reinterpret_cast<const SherpaOnnxOnlineStream *>(&state->streamHandle);
    };
    api.destroyStream = [](const SherpaOnnxOnlineStream *) { state->calls.push_back("destroy"); };
    api.setOption = [](const SherpaOnnxOnlineStream *, const char *key, const char *value) {
        CHECK(std::string(key) == "is_final" && std::string(value) == "1");
        CHECK(!state->finished);
        state->isFinal = true;
        state->calls.push_back("is_final=1");
    };
    api.finish = [](const SherpaOnnxOnlineStream *) {
        state->finished = state->ready = true;
        state->calls.push_back("finish");
    };
    api.ready = [](const SherpaOnnxOnlineRecognizer *, const SherpaOnnxOnlineStream *) -> int32_t {
        return state->ready ? 1 : 0;
    };
    api.decode = [](const SherpaOnnxOnlineRecognizer *, const SherpaOnnxOnlineStream *) {
        state->calls.push_back(state->isFinal ? "decode final" : "decode normal");
        state->ready = false;
    };
    return api;
}
} // namespace

TEST(stream_sherpa_config_mapping)
{
    asrhost::StreamRequest r;
    r.threads = 8;
    r.endpoint = {1800, 100, 15000};
    SherpaStreamFiles files{"model", "encoder", "decoder", "joiner", "tokens"};
    for (const auto *kind : {"zipformer2-ctc", "transducer", "paraformer"}) {
        r.kind = kind;
        const auto cfg = sherpaStreamConfig(r, files);
        CHECK(cfg.model_config.num_threads == 1 && std::string(cfg.decoding_method) == "greedy_search");
        CHECK(cfg.enable_endpoint == 1 && cfg.feat_config.sample_rate == 16000);
        CHECK(std::fabs(cfg.rule1_min_trailing_silence - 1.8f) < 0.001f);
        CHECK(cfg.rule2_min_trailing_silence == 0.5f && cfg.rule3_min_utterance_length == 15.f);
        CHECK(std::string(cfg.model_config.tokens) == "tokens" && std::string(cfg.model_config.provider) == "cpu");
        if (r.kind == "zipformer2-ctc") {
            CHECK(std::string(cfg.model_config.zipformer2_ctc.model) == "model");
            CHECK(!cfg.model_config.transducer.encoder && !cfg.model_config.paraformer.encoder);
        } else if (r.kind == "transducer") {
            CHECK(std::string(cfg.model_config.transducer.encoder) == "encoder");
            CHECK(std::string(cfg.model_config.transducer.decoder) == "decoder");
            CHECK(std::string(cfg.model_config.transducer.joiner) == "joiner");
            CHECK(!cfg.model_config.zipformer2_ctc.model && !cfg.model_config.paraformer.encoder);
        } else {
            CHECK(std::string(cfg.model_config.paraformer.encoder) == "encoder");
            CHECK(std::string(cfg.model_config.paraformer.decoder) == "decoder");
            CHECK(!cfg.model_config.transducer.encoder && !cfg.model_config.zipformer2_ctc.model);
        }
    }
    r.endpoint.rule2SilenceMs = 800;
    CHECK(sherpaStreamConfig(r, files).rule2_min_trailing_silence == 0.8f);
    const char *tokens[] = {"你", "好"};
    float timestamps[] = {0.1f, 0.3f};
    SherpaOnnxOnlineRecognizerResult result{};
    result.text = "你好"; result.tokens_arr = tokens; result.timestamps = timestamps; result.count = 2;
    auto copy = copySherpaStreamResult(result, 32000, 40000);
    CHECK(copy.text == "你好" && copy.tokens.size() == 2);
    CHECK(copy.tokens[0].beginMs == 2100 && copy.tokens[0].endMs == 2300);
    CHECK(copy.tokens[1].beginMs == 2300 && copy.tokens[1].endMs == 2500);
    timestamps[0] = -1; timestamps[1] = 9;
    copy = copySherpaStreamResult(result, 32000, 40000);
    CHECK(copy.tokens.front().beginMs == 2000 && copy.tokens.back().endMs == 2500);
    timestamps[0] = std::numeric_limits<float>::quiet_NaN();
    CHECK(copySherpaStreamResult(result, 0, 8000).tokens.size() == 1);
    result.timestamps = nullptr;
    CHECK(copySherpaStreamResult(result, 0, 8000).tokens.empty());
}

TEST(stream_sherpa_missing_model)
{
    Status st;
    auto engine = createStreamEngine("sherpa-onnx", "", &st);
    CHECK(engine && st.ok());
    Files files;
    asrhost::StreamRequest r;
    r.modelDir = files.dir;
    for (const auto *kind : {"zipformer2-ctc", "transducer", "paraformer"}) {
        r.kind = kind;
        std::string backend = "unchanged";
        const auto missing = engine->load(r, &backend);
        CHECK(missing.code == ErrorCode::ModelNotInstalled && backend.empty());
        CHECK(missing.message.find("tokens.txt") != std::string::npos);
    }
    files.put("tokens.txt");
    for (const auto *kind : {"zipformer2-ctc", "transducer", "paraformer"}) {
        r.kind = kind;
        CHECK(engine->load(r, nullptr).code == ErrorCode::ModelNotInstalled);
    }
    r.kind = "invalid";
    CHECK(engine->load(r, nullptr).code == ErrorCode::InvalidArgument);
    r.kind = "transducer";
    files.put("encoder-epoch-99-avg-1.int8.onnx");
    files.put("decoder-epoch-99-avg-1.onnx");
    CHECK(engine->load(r, nullptr).code == ErrorCode::ModelNotInstalled);
    files.put("joiner-epoch-99-avg-1.int8.onnx");
    SherpaStreamFiles resolved;
    CHECK(resolveSherpaStreamModel(r, resolved).ok());
    CHECK(resolved.encoder.find("encoder-epoch-99-avg-1.int8.onnx") != std::string::npos);
    r.kind = "zipformer2-ctc";
    files.put("model.onnx"); files.put("model.int8.onnx");
    CHECK(resolveSherpaStreamModel(r, resolved).ok());
    CHECK(resolved.model.find("model.int8.onnx") != std::string::npos);
    r.endpoint.rule1SilenceMs = -1;
    CHECK(engine->load(r, nullptr).code == ErrorCode::InvalidArgument);
}

TEST(stream_paraformer_is_final)
{
    Files files;
    for (const auto *name : {"tokens.txt", "encoder.onnx", "decoder.onnx", "model.onnx"}) files.put(name);
    ApiState recording;
    state = &recording;
    SherpaStreamEngine engine(recordingApi());
    asrhost::StreamRequest request;
    request.modelDir = files.dir;
    request.kind = "paraformer";
    CHECK(engine.load(request, nullptr).ok());
    engine.begin(32000);
    engine.inputFinished();
    engine.inputFinished(); // 幂等，不能二次终结 C API 输入。
    engine.decodeAvailable();
    CHECK((recording.calls == std::vector<std::string>{"begin", "is_final=1", "finish", "decode final"}));
    engine.begin(48000);
    CHECK(!recording.isFinal && !recording.finished);
    recording.ready = true;
    engine.decodeAvailable();
    CHECK(recording.calls.back() == "decode normal");
    CHECK(recording.calls[4] == "destroy" && recording.calls[5] == "begin");
    engine.inputFinished();
    engine.decodeAvailable();
    CHECK(recording.calls.back() == "decode final");
    request.kind = "zipformer2-ctc";
    CHECK(engine.load(request, nullptr).ok());
    recording.calls.clear();
    engine.begin(0);
    engine.inputFinished(); engine.decodeAvailable();
    CHECK((recording.calls == std::vector<std::string>{"begin", "finish", "decode normal"}));
    engine.requestCancel();
    recording.ready = true;
    engine.decodeAvailable();
    CHECK(recording.ready); // 取消后不再调用 C API decode。
    engine.begin(1600);
    recording.ready = true;
    engine.decodeAvailable();
    CHECK(recording.ready); // begin 不能把并发取消抹掉。
}
