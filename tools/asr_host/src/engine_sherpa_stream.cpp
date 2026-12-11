#include "engine_sherpa_stream.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace asrhost {
namespace {
using subtitle::ErrorCode;
using subtitle::Status;

bool validKind(const std::string &kind)
{
    return kind == "zipformer2-ctc" || kind == "transducer" || kind == "paraformer";
}

Status component(const std::filesystem::path &dir, const std::string &stem, std::string &out)
{
    // 优先规范文件名，再兼容 sherpa 发布包带 epoch/avg 后缀的文件名；只查本目录。
    for (const auto &suffix : {".int8.onnx", ".onnx"}) {
        const auto path = dir / (stem + suffix);
        std::error_code ec;
        if (std::filesystem::is_regular_file(path, ec)) { out = path.u8string(); return {}; }
    }
    std::vector<std::filesystem::path> quantized, plain;
    std::error_code ec;
    std::filesystem::directory_iterator it(dir, ec), end;
    while (!ec && it != end) {
        const auto path = it->path();
        const auto name = path.filename().u8string();
        if (it->is_regular_file(ec) && path.extension() == ".onnx"
            && (name.compare(0, stem.size() + 1, stem + "-") == 0
                || (stem == "model" && name.compare(0, 4, "ctc-") == 0)))
            (name.find(".int8.onnx") != std::string::npos ? quantized : plain).push_back(path);
        it.increment(ec);
    }
    const auto &choices = quantized.empty() ? plain : quantized;
    if (choices.size() == 1) { out = choices.front().u8string(); return {}; }
    if (choices.size() > 1)
        return Status::error(ErrorCode::InvalidArgument, "ambiguous stream model component: " + stem);
    return Status::error(ErrorCode::ModelNotInstalled, "stream model missing: " + stem + ".onnx in " + dir.u8string());
}
} // namespace

Status resolveSherpaStreamModel(const StreamRequest &request, SherpaStreamFiles &files)
try
{
    files = {};
    if (!validKind(request.kind)) return Status::error(ErrorCode::InvalidArgument, "unknown stream kind: " + request.kind);
    if (request.modelDir.empty()) return Status::error(ErrorCode::ModelNotInstalled, "stream modelDir is empty");
    std::error_code ec;
    const auto tokens = request.modelDir / "tokens.txt";
    if (!std::filesystem::is_regular_file(tokens, ec))
        return Status::error(ErrorCode::ModelNotInstalled, "stream model missing: tokens.txt");
    files.tokens = tokens.u8string();
    if (request.kind == "zipformer2-ctc") return component(request.modelDir, "model", files.model);
    auto st = component(request.modelDir, "encoder", files.encoder);
    if (!st.ok()) return st;
    st = component(request.modelDir, "decoder", files.decoder);
    if (!st.ok()) return st;
    return request.kind == "transducer" ? component(request.modelDir, "joiner", files.joiner) : Status{};
}
catch (const std::bad_alloc &) { throw; }
catch (const std::exception &e) { return Status::error(ErrorCode::EngineLoadFailed, e.what()); }

SherpaOnnxOnlineRecognizerConfig sherpaStreamConfig(const StreamRequest &request, const SherpaStreamFiles &files)
{
    if (!validKind(request.kind)) throw std::invalid_argument("unknown stream kind");
    SherpaOnnxOnlineRecognizerConfig cfg{};
    cfg.feat_config.sample_rate = 16000;
    cfg.feat_config.feature_dim = 80;
    auto &model = cfg.model_config;
    model.tokens = files.tokens.c_str();
    model.num_threads = 1;
    model.provider = "cpu";
    if (request.kind == "zipformer2-ctc") model.zipformer2_ctc.model = files.model.c_str();
    else if (request.kind == "transducer") {
        model.transducer.encoder = files.encoder.c_str();
        model.transducer.decoder = files.decoder.c_str();
        model.transducer.joiner = files.joiner.c_str();
    } else {
        model.paraformer.encoder = files.encoder.c_str();
        model.paraformer.decoder = files.decoder.c_str();
    }
    cfg.decoding_method = "greedy_search";
    cfg.enable_endpoint = 1;
    cfg.rule1_min_trailing_silence = static_cast<float>(request.endpoint.rule1SilenceMs) / 1000.f;
    cfg.rule2_min_trailing_silence = static_cast<float>(std::max(500, request.endpoint.rule2SilenceMs)) / 1000.f;
    cfg.rule3_min_utterance_length = static_cast<float>(request.endpoint.rule3MaxMs) / 1000.f;
    return cfg;
}

StreamResult copySherpaStreamResult(const SherpaOnnxOnlineRecognizerResult &r, int64_t begin, int64_t upto)
{
    StreamResult out;
    out.text = r.text ? r.text : "";
    if (!r.tokens_arr || !r.timestamps || begin < 0 || upto < begin) return out;
    const auto base = begin / 16, end = upto / 16;
    const double seconds = static_cast<double>(upto - begin) / 16000.0;
    auto ms = [&](double time) {
        return std::min(end, base + static_cast<int64_t>(std::llround(std::clamp(time, 0.0, seconds) * 1000.0)));
    };
    int64_t previous = base;
    for (int32_t i = 0; i < r.count; ++i) {
        if (!r.tokens_arr[i] || !std::isfinite(r.timestamps[i])) continue;
        subtitle::Word word;
        word.text = r.tokens_arr[i];
        word.beginMs = std::max(previous, ms(r.timestamps[i]));
        word.endMs = std::max(word.beginMs, i + 1 < r.count && std::isfinite(r.timestamps[i + 1])
                                              ? ms(r.timestamps[i + 1]) : end);
        previous = word.endMs;
        out.tokens.push_back(std::move(word));
    }
    return out;
}

SherpaStreamEngine::SherpaStreamEngine(SherpaStreamApi api)
    : m_api(api), m_recognizer(nullptr, api.destroy), m_stream(nullptr, api.destroyStream) {}

Status SherpaStreamEngine::load(const StreamRequest &request, std::string *backend)
try
{
    m_stream.reset();
    m_recognizer.reset();
    if (backend) backend->clear();
    if (!validKind(request.kind) || request.threads < 1 || request.endpoint.rule1SilenceMs <= 0
        || request.endpoint.rule2SilenceMs < 0 || request.endpoint.rule3MaxMs <= 0)
        return Status::error(ErrorCode::InvalidArgument, "invalid stream configuration");
    SherpaStreamFiles files;
    const auto st = resolveSherpaStreamModel(request, files);
    if (!st.ok()) return st;
    const auto cfg = sherpaStreamConfig(request, files);
    m_recognizer.reset(m_api.create(&cfg));
    if (!m_recognizer) return Status::error(ErrorCode::EngineLoadFailed, "could not load sherpa streaming model");
    m_paraformer = request.kind == "paraformer";
    m_cancelled.store(false);
    if (backend) *backend = "cpu";
    return {};
}
catch (const std::bad_alloc &) { throw; }
catch (const std::exception &e) { return Status::error(ErrorCode::EngineLoadFailed, e.what()); }

void SherpaStreamEngine::begin(int64_t at)
{
    if (!m_recognizer || at < 0) throw std::runtime_error("stream begin before load or invalid offset");
    m_stream.reset();
    // 每句重建 stream：时间戳从 0 开始，也确保上一句的 is_final 不残留。
    m_stream.reset(m_api.createStream(m_recognizer.get()));
    if (!m_stream) throw std::runtime_error("could not create sherpa online stream");
    m_begin = m_upto = at;
    m_finished = false;
}

void SherpaStreamEngine::accept(const float *pcm, size_t n)
{
    if (m_cancelled.load()) return;
    if (!m_stream || m_finished || (!pcm && n)) throw std::runtime_error("invalid sherpa stream input");
    // 分块避免 size_t 到 C API int32_t 的截断。
    while (n && !m_cancelled.load()) {
        const auto take = static_cast<int32_t>(std::min(n, static_cast<size_t>(std::numeric_limits<int32_t>::max())));
        m_api.accept(m_stream.get(), 16000, pcm, take);
        pcm += take;
        n -= static_cast<size_t>(take);
        m_upto += take;
    }
}

void SherpaStreamEngine::decodeAvailable()
{
    if (!m_stream) throw std::runtime_error("sherpa stream not begun");
    // C API 的单次 decode 无中断入口；取消在两块之间生效，不并发销毁 C API 对象。
    while (!m_cancelled.load() && m_api.ready(m_recognizer.get(), m_stream.get()))
        m_api.decode(m_recognizer.get(), m_stream.get());
}

StreamResult SherpaStreamEngine::result() const
{
    if (!m_stream) return {};
    std::unique_ptr<const SherpaOnnxOnlineRecognizerResult, decltype(SherpaStreamApi::destroyResult)>
        r(m_api.result(m_recognizer.get(), m_stream.get()), m_api.destroyResult);
    if (!r) throw std::runtime_error("sherpa stream returned no result");
    return copySherpaStreamResult(*r, m_begin, m_upto);
}

bool SherpaStreamEngine::endpoint() const
{
    return m_stream && m_api.endpoint(m_recognizer.get(), m_stream.get()) != 0;
}

void SherpaStreamEngine::inputFinished()
{
    if (m_cancelled.load() || m_finished) return;
    if (!m_stream) throw std::runtime_error("sherpa stream not begun");
    // D-5：不足整块的 Paraformer 尾音，必须在最后一次 decode 前设置 is_final。
    if (m_paraformer) m_api.setOption(m_stream.get(), "is_final", "1");
    m_api.finish(m_stream.get());
    m_finished = true;
}
void SherpaStreamEngine::requestCancel() noexcept { m_cancelled.store(true); }
} // namespace asrhost
