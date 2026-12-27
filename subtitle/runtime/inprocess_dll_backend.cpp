#include "subtitle/runtime/inprocess_dll_backend.h"

#include <algorithm>
#include <utility>

namespace subtitle {

namespace {
template<size_t Size>
std::string field(const char (&value)[Size])
{
    return std::string(value, std::find(value, value + Size, '\0'));
}
}

InProcessDllBackend::InProcessDllBackend(std::filesystem::path dll, AsrEngineLibrary &library)
    : m_dll(std::move(dll)), m_library(library) {}

InProcessDllBackend::~InProcessDllBackend() { close(); }

Status InProcessDllBackend::fromCapi(subrec_asr_status code) const
try {
    if (code == SUBREC_ASR_OK) return Status::success();
    char message[1024]{};
    m_api.lastError(message, sizeof(message));
    return Status::error(static_cast<ErrorCode>(code), field(message));
} catch (const std::bad_alloc &) {
    return Status::error(ErrorCode::OutOfMemory);
}

Status InProcessDllBackend::open(const EngineRequest &request, AsrBackendInfo *info)
try {
    if (m_engine.load()) return Status::error(ErrorCode::NotReady);
    if (m_cancelRequested) return Status::error(ErrorCode::Cancelled);
    auto loaded = m_library.load(m_dll);
    if (!loaded.ok()) return loaded;
    m_api = m_library.api();
    const auto version = m_api.getApiVersion();
    AsrBackendInfo details{"inproc", "cpu", "capi/" + std::to_string(version), version};

    const auto modelDir = request.modelDir.u8string();
    const auto vadModel = (m_dll.parent_path() / "silero_vad.onnx").u8string();
    subrec_asr_config config{};
    config.struct_size = sizeof(config);
    config.model_dir_utf8 = modelDir.c_str();
    config.vad_model_utf8 = vadModel.c_str();
    config.language = request.language.c_str();
    config.num_threads = request.threads;
    config.vad_threshold = request.vad.threshold;
    config.vad_min_speech_ms = request.vad.minSpeechMs;
    config.vad_min_silence_ms = request.vad.minSilenceMs;
    config.vad_speech_pad_ms = request.vad.speechPadMs;
    config.vad_max_segment_ms = request.vad.maxSegmentMs;
    std::string streamDir;
    if (request.stream && request.stream->kind == "rolling") {
        config.stream_kind = "rolling";
    } else if (request.stream && !request.stream->modelDir.empty()) {
        const auto &stream = *request.stream;
        streamDir = stream.modelDir.u8string();
        config.stream_model_dir_utf8 = streamDir.c_str();
        config.stream_kind = stream.kind.c_str();
        config.stream_rule1_ms = stream.endpoint.rule1SilenceMs;
        config.stream_rule2_ms = stream.endpoint.rule2SilenceMs;
        config.stream_rule3_ms = stream.endpoint.rule3MaxMs;
    }

    if (m_cancelRequested) return Status::error(ErrorCode::Cancelled);
    subrec_asr_engine *engine = nullptr;
    const auto code = m_api.create(&config, &engine);
    if (code != SUBREC_ASR_OK) return fromCapi(code);
    if (!engine) return Status::error(ErrorCode::InternalError, "missing ASR engine handle");
    m_engine.store(engine);
    if (m_cancelRequested) {
        m_api.requestCancel(engine);
        return Status::error(ErrorCode::Cancelled);
    }
    if (info) *info = std::move(details);
    return Status::success();
} catch (const std::bad_alloc &) {
    return Status::error(ErrorCode::OutOfMemory);
} catch (const std::filesystem::filesystem_error &) {
    return Status::error(ErrorCode::InvalidArgument);
} catch (...) {
    return Status::error(ErrorCode::InternalError);
}

Status InProcessDllBackend::accept(const float *pcm16k, size_t count, int64_t first16k)
{
    auto *engine = m_engine.load();
    if (!engine) return Status::error(ErrorCode::NotReady);
    return fromCapi(m_api.accept(engine, pcm16k, count, first16k));
}

Status InProcessDllBackend::markBoundary(int64_t at16k)
{
    auto *engine = m_engine.load();
    if (!engine) return Status::error(ErrorCode::NotReady);
    return fromCapi(m_api.markBoundary(engine, at16k));
}

Status InProcessDllBackend::append(const subrec_asr_result &result, std::vector<AsrResult> &out) const
{
    if ((result.kind != SUBREC_ASR_RESULT_FINAL && result.kind != SUBREC_ASR_RESULT_STREAM) ||
        result.text_length > m_text.size() || result.words_count > m_words.size() ||
        result.word_text_length > m_wordText.size())
        return Status::error(ErrorCode::InternalError, "invalid ASR result");

    AsrResult value;
    value.kind = result.kind == SUBREC_ASR_RESULT_FINAL ? AsrResultKind::Final : AsrResultKind::Stream;
    value.begin16k = result.begin16k;
    value.end16k = result.end16k;
    value.utt = result.utt;
    value.endpoint = result.endpoint != 0;
    value.forcedCut = result.forced_cut != 0;
    value.decodeMs = result.decode_ms;
    value.language = field(result.language);
    value.emotion = field(result.emotion);
    value.event = field(result.event);
    if (result.text_length) value.text.assign(m_text.data(), result.text_length);
    value.words.reserve(result.words_count);
    for (uint32_t index = 0; index < result.words_count; ++index) {
        const auto &word = m_words[index];
        if (word.text_offset > result.word_text_length || word.text_length > result.word_text_length - word.text_offset)
            return Status::error(ErrorCode::InternalError, "invalid ASR word offset");
        Word token{word.begin_ms, word.end_ms, {}, word.prob};
        if (word.text_length) token.text.assign(m_wordText.data() + word.text_offset, word.text_length);
        value.words.push_back(std::move(token));
    }
    out.push_back(std::move(value));
    return Status::success();
}

Status InProcessDllBackend::poll(std::vector<AsrResult> &out)
try {
    auto *engine = m_engine.load();
    if (!engine) return Status::error(ErrorCode::NotReady);
    for (;;) {
        subrec_asr_result result{};
        result.struct_size = sizeof(result);
        result.text = m_text.data();
        result.text_capacity = static_cast<uint32_t>(m_text.size());
        result.words = m_words.data();
        result.words_capacity = static_cast<uint32_t>(m_words.size());
        result.word_text = m_wordText.data();
        result.word_text_capacity = static_cast<uint32_t>(m_wordText.size());
        int32_t available = 0;
        const auto code = m_api.poll(engine, &result, &available);
        if (code == SUBREC_ASR_E_BUFFER_TOO_SMALL) {
            if (result.text_length <= m_text.size() && result.words_count <= m_words.size() &&
                result.word_text_length <= m_wordText.size())
                return Status::error(ErrorCode::InternalError, "invalid ASR buffer sizes");
            if (result.text_length > m_text.size()) m_text.resize(result.text_length);
            if (result.words_count > m_words.size()) m_words.resize(result.words_count);
            if (result.word_text_length > m_wordText.size()) m_wordText.resize(result.word_text_length);
            continue;
        }
        if (code != SUBREC_ASR_OK || !available) return fromCapi(code);
        auto status = append(result, out);
        if (!status.ok()) return status;
    }
} catch (const std::bad_alloc &) {
    return Status::error(ErrorCode::OutOfMemory);
} catch (...) {
    return Status::error(ErrorCode::InternalError);
}

Status InProcessDllBackend::flush(std::vector<AsrResult> &out)
{
    auto *engine = m_engine.load();
    if (!engine) return Status::error(ErrorCode::NotReady);
    const auto code = m_api.flush(engine);
    return code == SUBREC_ASR_OK ? poll(out) : fromCapi(code);
}

void InProcessDllBackend::requestCancel() noexcept
{
    m_cancelRequested.store(true);
    if (auto *engine = m_engine.load()) m_api.requestCancel(engine);
}

void InProcessDllBackend::close() noexcept
{
    if (auto *engine = m_engine.exchange(nullptr)) m_api.destroy(engine);
    m_cancelRequested.store(false);
}

}
