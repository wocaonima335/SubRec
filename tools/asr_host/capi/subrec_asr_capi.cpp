#include "subrec_asr_capi.h"

#include "asr_engine.h"
#if !SUBREC_ASR_CAPI_FAKE
#include "engine_sherpa.h"
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace {
using subtitle::kAsrSamplesPerMs;
constexpr int64_t kVadFrame = 512;
thread_local char lastError[1024]{};
std::mutex logMutex;
subrec_asr_log_fn logCallback = nullptr;
void *logUser = nullptr;
#if SUBREC_ASR_CAPI_FAKE
std::mutex fakeRngMutex;
#else
std::filesystem::path resolveVadModel(const char *configured)
{
    if (configured && *configured) return std::filesystem::u8path(configured);

    static constexpr wchar_t moduleAnchor = 0;
#ifdef _WIN32
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            &moduleAnchor, &module))
        return {};
    std::wstring filename(512, L'\0');
    for (;;) {
        const auto length = GetModuleFileNameW(module, filename.data(), static_cast<DWORD>(filename.size()));
        if (!length) return {};
        if (length < filename.size()) {
            filename.resize(length);
            break;
        }
        filename.resize(filename.size() * 2);
    }
#else
    Dl_info info{};
    if (!dladdr(&moduleAnchor, &info) || !info.dli_fname || !*info.dli_fname) return {};
    std::error_code error;
    const auto filename = std::filesystem::absolute(info.dli_fname, error);
    if (error) return {};
#endif
    return std::filesystem::path(filename).parent_path() / "silero_vad.onnx";
}
#endif

void logMessage(const char *message)
{
    subrec_asr_log_fn callback;
    void *user;
    {
        std::lock_guard<std::mutex> lock(logMutex);
        callback = logCallback;
        user = logUser;
    }
    if (callback) callback(1, message, user);
}

void copyString(char *dest, size_t capacity, const char *source) noexcept
{
    if (!dest || !capacity) return;
    const auto length = std::min(capacity - 1, std::strlen(source));
    std::memcpy(dest, source, length);
    dest[length] = '\0';
}

subrec_asr_status fail(subrec_asr_status code, const char *message) noexcept
{
    copyString(lastError, sizeof(lastError), message);
    return code;
}

subrec_asr_status failure(const subtitle::Status &status)
{
    using subtitle::ErrorCode;
    auto code = static_cast<subrec_asr_status>(status.code);
    switch (status.code) {
    case ErrorCode::EngineUnknown:
    case ErrorCode::ModelNotInstalled:
    case ErrorCode::NotSupported: code = SUBREC_ASR_E_ENGINE_LOAD_FAILED; break;
    case ErrorCode::EngineNotLoaded: code = SUBREC_ASR_E_NOT_READY; break;
    case ErrorCode::EngineInputTooLong: code = SUBREC_ASR_E_INVALID_ARGUMENT; break;
    default: break;
    }
    return fail(code, status.message.c_str());
}

template<class Operation>
auto guarded(Operation operation) noexcept -> decltype(operation())
{
    using Result = decltype(operation());
    subrec_asr_status code;
    try {
        return operation();
    } catch (const std::bad_alloc &) {
        code = fail(SUBREC_ASR_E_OUT_OF_MEMORY, "out of memory");
    } catch (const std::exception &exception) {
        code = fail(SUBREC_ASR_E_INTERNAL, exception.what());
    } catch (...) {
        code = fail(SUBREC_ASR_E_INTERNAL, "unknown exception");
    }
    if constexpr (std::is_same_v<Result, subrec_asr_status>) return code;
    else return Result();
}

bool validConfig(const subrec_asr_config &config)
{
    constexpr int maxMs = std::numeric_limits<int>::max() / kAsrSamplesPerMs;
    return config.struct_size >= sizeof(config) && config.model_dir_utf8 && *config.model_dir_utf8 &&
        config.num_threads >= 0 && std::isfinite(config.vad_threshold) &&
        config.vad_threshold >= 0 && config.vad_threshold <= 1 &&
        config.vad_min_speech_ms >= 0 && config.vad_min_speech_ms <= maxMs &&
        config.vad_min_silence_ms >= 0 && config.vad_min_silence_ms <= maxMs &&
        config.vad_speech_pad_ms >= 0 && config.vad_max_segment_ms >= 0 &&
        (config.vad_max_segment_ms == 0 || config.vad_max_segment_ms > kVadFrame / kAsrSamplesPerMs) &&
        config.stream_rule1_ms >= 0 && config.stream_rule2_ms >= 0 && config.stream_rule3_ms >= 0;
}

struct QueuedResult {
    subtitle::FinalSegment segment;
    subrec_asr_result_kind kind = SUBREC_ASR_RESULT_FINAL;
    int64_t utt = 0;
    bool endpoint = false;
};

subrec_asr_status copyResult(const QueuedResult &result, subrec_asr_result &out)
{
    const auto &segment = result.segment;
    if (segment.text.size() > UINT32_MAX || segment.words.size() > UINT32_MAX)
        return fail(SUBREC_ASR_E_INTERNAL, "result exceeds ABI limits");
    out.text_length = static_cast<uint32_t>(segment.text.size());
    out.words_count = static_cast<uint32_t>(segment.words.size());
    out.word_text_length = 0;
    for (const auto &word : segment.words) {
        if (word.text.size() > UINT32_MAX - out.word_text_length)
            return fail(SUBREC_ASR_E_INTERNAL, "word text exceeds ABI limits");
        out.word_text_length += static_cast<uint32_t>(word.text.size());
    }
    if (out.text_capacity < out.text_length || out.words_capacity < out.words_count ||
        out.word_text_capacity < out.word_text_length)
        return fail(SUBREC_ASR_E_BUFFER_TOO_SMALL, "result buffer too small");

    out.kind = result.kind;
    out.begin16k = segment.begin16k;
    out.end16k = segment.end16k;
    out.utt = result.utt;
    out.endpoint = result.endpoint;
    out.forced_cut = segment.forcedCut;
    out.decode_ms = segment.decodeMs;
    copyString(out.language, sizeof(out.language), segment.language.c_str());
    copyString(out.emotion, sizeof(out.emotion), segment.emotion.c_str());
    copyString(out.event, sizeof(out.event), segment.event.c_str());
    if (out.text_length) std::memcpy(out.text, segment.text.data(), out.text_length);
    uint32_t offset = 0;
    for (uint32_t index = 0; index < out.words_count; ++index) {
        const auto &word = segment.words[index];
        const auto length = static_cast<uint32_t>(word.text.size());
        out.words[index] = {word.beginMs, word.endMs, offset, length, word.prob};
        if (length) std::memcpy(out.word_text + offset, word.text.data(), length);
        offset += length;
    }
    return SUBREC_ASR_OK;
}

class CapiEngine {
public:
    subrec_asr_status load(const subrec_asr_config &config)
    {
        subtitle::EngineRequest request;
        request.modelDir = std::filesystem::u8path(config.model_dir_utf8);
        if (config.language) request.language = config.language;
        if (config.num_threads) request.threads = config.num_threads;
        auto &vad = request.vad;
        if (config.vad_threshold) vad.threshold = config.vad_threshold;
        if (config.vad_min_speech_ms) vad.minSpeechMs = config.vad_min_speech_ms;
        if (config.vad_min_silence_ms) vad.minSilenceMs = config.vad_min_silence_ms;
        vad.speechPadMs = config.vad_speech_pad_ms;
        if (config.vad_max_segment_ms) vad.maxSegmentMs = config.vad_max_segment_ms;
        m_maxSegment = int64_t(vad.maxSegmentMs) * kAsrSamplesPerMs;
        m_history = (int64_t(vad.minSpeechMs) + vad.speechPadMs) * kAsrSamplesPerMs + kVadFrame;

        subtitle::Status status;
        std::string options;
#if SUBREC_ASR_CAPI_FAKE
        request.engineId = "fake";
        std::error_code error;
        std::filesystem::directory_iterator modelFiles(request.modelDir, error);
        if (error) return fail(SUBREC_ASR_E_ENGINE_LOAD_FAILED, "cannot read model directory");
        if (request.language == "en") options = "lang=en";
        for (const auto *text : {"clause", "decimal", "wobble", "song", "lyric", "hum"})
            if (request.language == std::string("fake:") + text) options = std::string("lang=") + text;
        m_fakeMode = request.language;
        m_vad = asrhost::createVad(request, &status);
#else
        request.engineId = "sherpa-onnx";
        const auto bufferMs = int64_t(vad.maxSegmentMs) + vad.minSpeechMs + vad.minSilenceMs + 1000;
        if (vad.threshold >= 1.f || bufferMs > INT32_MAX / kAsrSamplesPerMs)
            return fail(SUBREC_ASR_E_INVALID_ARGUMENT, "invalid Silero VAD configuration");
        const auto model = resolveVadModel(config.vad_model_utf8);
        if (model.empty()) return fail(SUBREC_ASR_E_VAD_LOAD_FAILED, "cannot locate ASR engine library for Silero VAD");
        std::error_code error;
        if (!std::filesystem::is_regular_file(model, error))
            return fail(SUBREC_ASR_E_VAD_LOAD_FAILED, ("Silero model missing: " + model.u8string()).c_str());
#if defined(_WIN32) && defined(PF_AVX2_INSTRUCTIONS_AVAILABLE)
        if (!IsProcessorFeaturePresent(PF_AVX2_INSTRUCTIONS_AVAILABLE))
            return fail(SUBREC_ASR_E_CPU_UNSUPPORTED, "ASR requires AVX2 support");
#endif
        m_vad = asrhost::createSherpaVad(request, &status, model);
#endif
        if (!m_vad) return failure(status);
        m_engine = asrhost::createEngine(request.engineId, options, &status);
        if (!m_engine) return failure(status);
        {
#if SUBREC_ASR_CAPI_FAKE
            std::lock_guard<std::mutex> lock(fakeRngMutex);
#endif
            status = m_engine->load(request, nullptr);
        }
        if (!status.ok()) return failure(status);
        if (config.stream_kind && std::strcmp(config.stream_kind, "rolling") == 0) {
            m_rolling = true; // drafts come from the final model, no second model to load
        } else if (config.stream_model_dir_utf8 && *config.stream_model_dir_utf8) {
            asrhost::StreamRequest stream;
            stream.engineId = request.engineId;
            stream.modelDir = std::filesystem::u8path(config.stream_model_dir_utf8);
#if !SUBREC_ASR_CAPI_FAKE
            stream.kind = "paraformer";
            stream.endpoint.rule3MaxMs = subtitle::StreamRequest::Endpoint{}.rule3MaxMs;
#endif
            if (config.stream_kind && *config.stream_kind) stream.kind = config.stream_kind;
            if (stream.kind != "paraformer" && stream.kind != "zipformer2-ctc" && stream.kind != "transducer")
                return fail(SUBREC_ASR_E_INVALID_ARGUMENT, "invalid stream kind");
            if (config.stream_rule1_ms) stream.endpoint.rule1SilenceMs = config.stream_rule1_ms;
            stream.endpoint.rule2SilenceMs = config.stream_rule2_ms;
            if (config.stream_rule3_ms) stream.endpoint.rule3MaxMs = config.stream_rule3_ms;
            m_stream = asrhost::createStreamEngine(stream.engineId, {}, &status);
            if (m_stream) status = m_stream->load(stream, nullptr);
            if (!m_stream || !status.ok()) {
#if SUBREC_ASR_CAPI_FAKE
                return failure(status);
#else
                m_stream.reset();
                logMessage(("stream disabled: " + status.message).c_str());
#endif
            }
        }
        logMessage("ASR engine ready");
        return SUBREC_ASR_OK;
    }

    subrec_asr_status accept(const float *pcm, size_t count, int64_t first16k)
    {
        constexpr int64_t limit = INT64_MAX - int64_t(INT32_MAX) * kAsrSamplesPerMs - kVadFrame;
        if (!pcm || !count || first16k < m_end || (!m_restart && first16k != m_end) ||
            first16k > limit || count > uint64_t(limit - first16k) || count > m_pcm.max_size() - m_pcm.size())
            return fail(SUBREC_ASR_E_INVALID_ARGUMENT, "invalid or discontinuous PCM");
        if (m_cancelled) return cancelled();
        if (m_finished) return fail(SUBREC_ASR_E_NOT_READY, "engine already flushed");
        if (m_restart) {
            m_vad->reset(first16k);
            m_base = m_vadThrough = m_decodedThrough = m_draftThrough = m_probeThrough = first16k;
            m_draft = {};
            m_song = m_songEnd = -1;
            m_restart = false;
        }
        m_pcm.insert(m_pcm.end(), pcm, pcm + count);
        m_end = first16k + static_cast<int64_t>(count);
        if (m_stream && !m_streamFailed) draft(pcm, count, first16k);
        if (m_cancelled) return cancelled();
        const auto code = advance(false, false);
        return code == SUBREC_ASR_OK && m_rolling ? roll() : code;
    }

    subrec_asr_status seal(bool boundary, int64_t at16k = 0)
    {
        if (boundary && at16k < m_end) return fail(SUBREC_ASR_E_INVALID_ARGUMENT, "boundary before PCM end");
        if (m_cancelled) return cancelled();
        if (m_finished) return boundary ? fail(SUBREC_ASR_E_NOT_READY, "engine already flushed") : SUBREC_ASR_OK;
        if (!m_restart) {
            if (m_streamBegin >= 0) draft(nullptr, 0, m_end);
            if (m_cancelled) return cancelled();
            const auto code = advance(true, boundary);
            if (code != SUBREC_ASR_OK) return code;
            m_pcm.clear();
            m_restart = true;
        }
        if (boundary) m_end = at16k;
        else m_finished = true;
        return SUBREC_ASR_OK;
    }

    subrec_asr_status poll(subrec_asr_result &out, int32_t &available)
    {
        if (m_cancelled) return cancelled();
        if (m_results.empty()) return SUBREC_ASR_OK;
        const auto code = copyResult(m_results.front(), out);
        if (code == SUBREC_ASR_OK) {
            m_results.pop_front();
            available = 1;
        }
        return code;
    }

    void requestCancel() noexcept
    {
        m_cancelled.store(true);
#if !SUBREC_ASR_CAPI_FAKE
        m_engine->requestCancel();
        if (m_stream) m_stream->requestCancel();
#endif
    }

private:
    static subrec_asr_status cancelled() { return fail(SUBREC_ASR_E_CANCELLED, "cancelled"); }

    void draft(const float *pcm, size_t count, int64_t first16k)
    try
    {
        if (pcm) {
            if (m_streamBegin < 0) {
                m_stream->begin(first16k);
                m_streamBegin = first16k;
            }
            m_stream->accept(pcm, count);
        } else {
            m_stream->inputFinished();
        }
#if !SUBREC_ASR_CAPI_FAKE
        const auto start = std::chrono::steady_clock::now();
#endif
        m_stream->decodeAvailable();
        if (m_cancelled) return;
        const bool endpoint = !pcm || m_stream->endpoint();
        auto stream = m_stream->result();
        if (!stream.text.empty()) {
            QueuedResult result;
            result.kind = SUBREC_ASR_RESULT_STREAM;
            result.utt = m_utt;
            result.endpoint = endpoint;
            result.segment.begin16k = m_streamBegin;
            result.segment.end16k = m_end;
#if !SUBREC_ASR_CAPI_FAKE
            result.segment.decodeMs = std::chrono::duration<float, std::milli>(
                std::chrono::steady_clock::now() - start).count();
#endif
            result.segment.text = std::move(stream.text);
            result.segment.words = std::move(stream.tokens);
            m_results.push_back(std::move(result));
        }
        if (endpoint) {
            ++m_utt;
            m_streamBegin = -1;
        }
    }
    catch (const std::runtime_error &error) {
        if constexpr (SUBREC_ASR_CAPI_FAKE) {
            throw;
        } else {
            m_streamFailed = true;
            m_streamBegin = -1;
            logMessage((std::string("stream disabled: ") + error.what()).c_str());
        }
    }

    // SenseVoice writes punctuation as tokens of its own.
    static bool isPunctuation(const std::string &token)
    {
        for (const char *mark : {"，", "。", "？", "！", "、", "；", "：", ",", ".", "?", "!"})
            if (token == mark) return true;
        return false;
    }

    // A place where a sentence may be cut. The point of "1.94" and the comma of "1,000" are not.
    static bool isClauseMark(const std::vector<subtitle::Word> &words, size_t i)
    {
        const auto digit = [](char c) { return c >= '0' && c <= '9'; };
        if (!isPunctuation(words[i].text)) return false;
        return !(words[i].text.size() == 1 && i && i + 1 < words.size() && !words[i - 1].text.empty() &&
                 !words[i + 1].text.empty() && digit(words[i - 1].text.back()) && digit(words[i + 1].text.front()));
    }

    // Speech without a usable mark still has to be cut somewhere: at the quietest 60 ms of its
    // last 2.5 s, which is between words more often than not.
    int64_t quietCut(int64_t begin, int64_t limit) const
    {
        constexpr int64_t window = 60 * kAsrSamplesPerMs, step = 10 * kAsrSamplesPerMs;
        const auto from = std::max(begin + (limit - begin) / 2, limit - 2500 * kAsrSamplesPerMs);
        auto best = limit;
        auto lowest = std::numeric_limits<double>::max();
        for (auto at = from; at + window <= limit; at += step) {
            double energy = 0;
            for (auto i = at; i < at + window; ++i) {
                const double v = m_pcm[size_t(i - m_base)];
                energy += v * v;
            }
            if (energy < lowest) { lowest = energy; best = at + window / 2; }
        }
        return best;
    }

    // Words that carry text: Han characters or pieces of Latin words, not marks.
    static size_t spokenCount(const std::vector<subtitle::Word> &words, size_t count = SIZE_MAX)
    {
        return size_t(std::count_if(words.begin(), words.begin() + ptrdiff_t(std::min(count, words.size())),
                                    [](const auto &w) { return !isPunctuation(w.text); }));
    }

    // How long a rest has to be to end a sung line before words[count]. Slow songs rest inside
    // their lines, for longer than fast ones do between them: a line of a few characters waits
    // for a long rest, a longer one for a rest that stands out from its own pace.
    static int64_t lineRestMs(const std::vector<subtitle::Word> &words, size_t count)
    {
        constexpr int64_t restMs = 900, shortLineRestMs = 1800;
        std::vector<int64_t> gaps;
        int64_t previous = -1;
        for (size_t i = 0; i < count; ++i) {
            if (isPunctuation(words[i].text)) continue;
            if (previous >= 0) gaps.push_back(words[i].beginMs - previous);
            previous = words[i].beginMs;
        }
        if (gaps.size() + 1 < kSongLineChars) return shortLineRestMs;
        std::nth_element(gaps.begin(), gaps.begin() + ptrdiff_t(gaps.size() / 2), gaps.end());
        return std::max(restMs, 2 * gaps[gaps.size() / 2]);
    }

    bool sentenceOpen() const { return m_song >= 0 || m_vad->inSpeech(); }
    int64_t sentenceBegin() const
    {
        return std::max({m_song >= 0 ? m_song : m_vad->openSegmentBegin16k(), m_decodedThrough, m_base});
    }

    subrec_asr_status readPass(int64_t begin, subtitle::FinalSegment &pass)
    {
        pass.begin16k = begin;
        pass.end16k = m_end;
#if SUBREC_ASR_CAPI_FAKE
        std::lock_guard<std::mutex> lock(fakeRngMutex);
#endif
        const auto status = m_engine->recognize(m_pcm.data() + (begin - m_base), size_t(m_end - begin),
                                                asrhost::RecognizeKind::Partial, pass);
        if (m_cancelled) return cancelled();
        return status.ok() ? SUBREC_ASR_OK : failure(status);
    }

    void queueDraft(subtitle::FinalSegment pass)
    {
        // The model closes every pass with a mark; the sentence is still being spoken.
        while (!pass.words.empty() && isPunctuation(pass.words.back().text)) {
            const auto &mark = pass.words.back().text;
            if (pass.text.size() < mark.size() || pass.text.compare(pass.text.size() - mark.size(), mark.size(), mark)) break;
            pass.text.resize(pass.text.size() - mark.size());
            pass.words.pop_back();
        }
        if (pass.text.empty()) return;
        QueuedResult draft;
        draft.kind = SUBREC_ASR_RESULT_STREAM;
        draft.utt = m_utt;
        draft.segment = std::move(pass);
        m_results.push_back(std::move(draft));
    }

    // To Silero, singing over music is no speech at all, at any threshold. The recogniser does read
    // the words, and of music without a voice it makes nothing or a single character. So while the
    // detector hears nothing but the sound is not silent, let the recogniser listen to the last
    // seconds; text of a few characters opens a sentence that stays open while words keep coming.
    subrec_asr_status listenForSong()
    {
        constexpr int64_t second = 1000 * kAsrSamplesPerMs;
        const bool recent = m_songEnd >= 0 && m_end - m_songEnd < 15 * second; // between two verses
        const auto begin = std::max({m_end - kSongWindow, m_decodedThrough, m_base});
        if (m_end - begin < (recent ? 2 : 3) * second || m_end - m_probeThrough < (recent ? 1 : 2) * second)
            return SUBREC_ASR_OK;
        m_probeThrough = m_end;
        double energy = 0;
        for (auto i = begin; i < m_end; ++i) energy += double(m_pcm[size_t(i - m_base)]) * m_pcm[size_t(i - m_base)];
        if (energy < 3e-5 * double(m_end - begin)) return SUBREC_ASR_OK; // under -45 dBFS
        subtitle::FinalSegment pass;
        const auto code = readPass(begin, pass);
        if (code != SUBREC_ASR_OK) return code;
        if (spokenCount(pass.words) < (recent ? 3u : 4u)) return SUBREC_ASR_OK;
        const auto first = std::find_if(pass.words.begin(), pass.words.end(), [](const auto &w) { return !isPunctuation(w.text); });
        m_song = std::clamp((first->beginMs - 200) * kAsrSamplesPerMs, begin, m_end - 1);
        pass.begin16k = m_song;
        m_draft = pass;
        m_draftThrough = m_end;
        queueDraft(std::move(pass));
        return SUBREC_ASR_OK;
    }

    // Rolling drafts: the final model re-reads the open sentence about twice a second, so a
    // draft is as accurate as the final. A clause that two passes agree on and that ended over
    // a second ago is final at once: the next pass starts after it. That keeps every pass short
    // and cuts long speech at punctuation instead of in the middle of a word. Every pass costs
    // more the longer the sentence is, so after 5 s it is enough that both passes put a mark at
    // the same place, whatever they made of the words, and after 7 s the mark of one pass will do.
    subrec_asr_status roll()
    {
        constexpr int64_t firstPass = 600 * kAsrSamplesPerMs, step = 400 * kAsrSamplesPerMs;
        constexpr int64_t settledMs = 1000, minClauseMs = 1500;
        constexpr int64_t longMs = 5000, longSettledMs = 700, urgentMs = 7000, urgentSettledMs = 500, samePlaceMs = 300;
        constexpr int64_t songOverMs = 2000, songUrgentMs = 9000;
        if (!sentenceOpen()) return listenForSong();
        const auto begin = sentenceBegin();
        // Audio time between passes stays above 1.25 x the last decode, so passes never pile up.
        const auto wait = std::max(step, int64_t(m_draft.decodeMs * 1.25f) * kAsrSamplesPerMs);
        if (m_end - begin < firstPass || m_end - m_draftThrough < wait) return SUBREC_ASR_OK;

        subtitle::FinalSegment pass;
        const auto code = readPass(begin, pass);
        if (code != SUBREC_ASR_OK) return code;
        m_draftThrough = m_end;

        const auto nowMs = m_end / kAsrSamplesPerMs, beginMs = begin / kAsrSamplesPerMs;
        if (m_song >= 0) {
            const auto last = std::find_if(pass.words.rbegin(), pass.words.rend(), [](const auto &w) { return !isPunctuation(w.text); });
            if (last == pass.words.rend() || nowMs - last->beginMs >= songOverMs) { // the voice has stopped
                if (spokenCount(pass.words) > 1) {
                    QueuedResult line;
                    line.segment = std::move(pass);
                    line.segment.id = m_nextId++;
                    m_results.push_back(std::move(line));
                }
                m_decodedThrough = m_songEnd = m_probeThrough = m_end;
                m_song = -1;
                m_draft = {};
                ++m_utt;
                return SUBREC_ASR_OK;
            }
        }

        std::string joined;
        for (const auto &word : pass.words) joined += word.text;
        size_t settled = 0; // words of the clause that becomes final now
        int64_t restCutMs = -1; // sung lines end at a rest, mostly without a mark
        if (joined == pass.text && m_draft.begin16k == begin) {
            const auto count = std::min(pass.words.size(), m_draft.words.size());
            // Lyrics are shown line by line, and the model likes a mark after the first two or
            // three words of a line ("在我眼中，你是谁"): that one does not end a sung line.
            const auto endsClause = [&](size_t i) {
                return isClauseMark(pass.words, i) && pass.words[i].endMs - beginMs >= minClauseMs &&
                       (m_song < 0 || spokenCount(pass.words, i) >= kSongLineChars);
            };
            for (size_t i = 0; i + 1 < count && pass.words[i].text == m_draft.words[i].text; ++i)
                if (endsClause(i) && pass.words[i].endMs + settledMs <= nowMs) settled = i + 1;
            const auto samePlace = [&](const subtitle::Word &mark) {
                for (size_t i = 0; i < m_draft.words.size(); ++i)
                    if (isClauseMark(m_draft.words, i) &&
                        std::abs(m_draft.words[i].beginMs - mark.beginMs) <= samePlaceMs) return true;
                return false;
            };
            const bool urgent = nowMs - beginMs >= urgentMs;
            if (!settled && nowMs - beginMs >= longMs)
                for (size_t i = 0; i + 1 < pass.words.size(); ++i)
                    if (endsClause(i) && pass.words[i].endMs + (urgent ? urgentSettledMs : longSettledMs) <= nowMs &&
                        (urgent || samePlace(pass.words[i])))
                        settled = i + 1;
            if (!settled && m_song >= 0) {
                const bool tooLong = nowMs - beginMs >= songUrgentMs;
                int64_t longest = 0;
                size_t previous = pass.words.size();
                for (size_t i = 0; i < pass.words.size(); ++i) {
                    if (!tooLong && (i >= count || pass.words[i].text != m_draft.words[i].text)) break;
                    if (isPunctuation(pass.words[i].text)) continue;
                    if (previous < i && pass.words[i].beginMs - beginMs >= minClauseMs) {
                        const auto rest = pass.words[i].beginMs - pass.words[previous].beginMs;
                        if (rest > longest && (tooLong || rest >= lineRestMs(pass.words, i))) {
                            longest = rest;
                            restCutMs = pass.words[i].beginMs - std::min<int64_t>(100, rest / 2);
                            settled = i;
                        }
                    }
                    previous = i;
                }
            }
        }
        if (settled) {
            // Token times are spikes inside the sounds: cut half way between the mark and the next word.
            const auto &mark = pass.words[settled - 1];
            const auto cut = std::clamp((restCutMs >= 0 ? restCutMs : (mark.beginMs + mark.endMs) / 2) * kAsrSamplesPerMs,
                                        begin + 1, m_end - 1);
            QueuedResult clause;
            clause.segment = pass;
            clause.segment.id = m_nextId++;
            clause.segment.end16k = cut;
            clause.segment.words.resize(settled);
            clause.segment.words.back().endMs = cut / kAsrSamplesPerMs;
            clause.segment.text.clear();
            for (const auto &word : clause.segment.words) clause.segment.text += word.text;
            m_results.push_back(std::move(clause));
            m_decodedThrough = cut;
            ++m_utt;
            pass.words.erase(pass.words.begin(), pass.words.begin() + settled);
            pass.begin16k = cut;
            pass.text.clear();
            for (const auto &word : pass.words) pass.text += word.text;
        }
        m_draft = pass;
        queueDraft(std::move(pass));
        return SUBREC_ASR_OK;
    }

    subrec_asr_status decode(int64_t begin, int64_t end, bool forced)
    {
        if (m_cancelled) return cancelled();
#if SUBREC_ASR_CAPI_FAKE
        if (m_fakeMode == "fake:throw") throw std::runtime_error("fake decode exception");
        if (m_fakeMode == "fake:bad_alloc") throw std::bad_alloc();
        if (m_fakeMode == "fake:slow") {
            logMessage("fake decode started");
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (std::chrono::steady_clock::now() < deadline) {
                if (m_cancelled) return cancelled();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
#endif
        QueuedResult result;
        auto &segment = result.segment;
        segment.id = m_nextId++;
        segment.begin16k = begin;
        segment.end16k = end;
        segment.forcedCut = forced;
        subtitle::Status status;
        {
#if SUBREC_ASR_CAPI_FAKE
            std::lock_guard<std::mutex> lock(fakeRngMutex);
#endif
            status = m_engine->recognize(m_pcm.data() + (begin - m_base), size_t(end - begin),
                                         asrhost::RecognizeKind::Final, segment);
        }
        if (m_cancelled) return cancelled();
        if (!status.ok()) return failure(status);
        m_results.push_back(std::move(result));
        m_decodedThrough = end;
        if (m_rolling) {
            ++m_utt;
            m_draft = {};
        }
        return SUBREC_ASR_OK;
    }

    subrec_asr_status advance(bool finish, bool forced)
    {
        std::vector<std::pair<int64_t, int64_t>> closed;
        while (m_vadThrough < m_end) {
            if (m_cancelled) return cancelled();
            const auto frame = kVadFrame - m_vadThrough % kVadFrame;
            if (!finish && m_end - m_vadThrough < frame) break;
            const auto count = std::min(frame, m_end - m_vadThrough);
            m_vad->feed(m_pcm.data() + (m_vadThrough - m_base), size_t(count), m_vadThrough, closed);
            m_vadThrough += count;
        }
        auto natural = closed.size();
        if (finish) m_vad->finish(closed);
        if (m_song >= 0) { // the open song line covers whatever the detector closed meanwhile
            closed.clear();
            natural = 0;
            if (finish) closed.emplace_back(sentenceBegin(), m_end);
        }
        if (m_cancelled) return cancelled();
        for (size_t index = 0; index < closed.size(); ++index) {
            auto [begin, end] = closed[index];
            begin = std::max({begin, m_base, m_decodedThrough});
            end = std::min(end, m_end);
            while (begin < end) {
                const auto cut = begin + std::min(m_maxSegment, end - begin);
                const auto code = decode(begin, cut, cut < end || (forced && index >= natural));
                if (code != SUBREC_ASR_OK) return code;
                begin = cut;
            }
        }
        if (finish) {
            m_song = -1;
            return SUBREC_ASR_OK;
        }
        auto keep = m_vadThrough - (m_rolling ? std::max(m_history, kSongWindow) : m_history);
        if (sentenceOpen()) {
            keep = sentenceBegin();
            while (m_maxSegment > 0 && m_end - keep >= m_maxSegment) {
                auto cut = std::min(keep + m_maxSegment, m_end);
                if (m_rolling) cut = quietCut(keep, cut);
                if (cut <= keep) break;
                const auto code = decode(keep, cut, true);
                if (code != SUBREC_ASR_OK) return code;
                keep = cut;
            }
        }
        keep = std::min(m_vadThrough, std::max(keep, m_decodedThrough));
        if (keep > m_base) {
            m_pcm.erase(m_pcm.begin(), m_pcm.begin() + (keep - m_base));
            m_base = keep;
        }
        return SUBREC_ASR_OK;
    }

    std::atomic<bool> m_cancelled{false};
    std::unique_ptr<asrhost::IVad> m_vad;
    std::unique_ptr<asrhost::IAsrEngine> m_engine;
    std::unique_ptr<asrhost::IStreamEngine> m_stream;
    std::vector<float> m_pcm;
    std::deque<QueuedResult> m_results;
    int64_t m_base = 0, m_end = 0, m_vadThrough = 0, m_decodedThrough = 0;
    int64_t m_maxSegment = 0, m_history = 0, m_nextId = 0;
    int64_t m_streamBegin = -1, m_utt = 0;
    subtitle::FinalSegment m_draft; // last rolling pass over the open sentence
    int64_t m_draftThrough = 0;
    static constexpr int64_t kSongWindow = 5000 * kAsrSamplesPerMs;
    static constexpr size_t kSongLineChars = 6; // a sung line this long may end at a mark or a short rest
    int64_t m_song = -1;            // begin of the open sung line, -1 = none
    int64_t m_songEnd = -1;         // where the last one ended
    int64_t m_probeThrough = 0;     // last time the recogniser listened for singing
    bool m_rolling = false;
    bool m_restart = true, m_finished = false, m_streamFailed = false;
#if SUBREC_ASR_CAPI_FAKE
    std::string m_fakeMode;
#endif
};
}

struct subrec_asr_engine final : CapiEngine {};

extern "C" {
uint32_t SUBREC_ASR_CALL subrec_asr_get_api_version(void)
{
    return guarded([] { return SUBREC_ASR_CAPI_VERSION; });
}

void SUBREC_ASR_CALL subrec_asr_set_log_callback(subrec_asr_log_fn callback, void *user)
{
    guarded([&] {
        std::lock_guard<std::mutex> lock(logMutex);
        logCallback = callback;
        logUser = user;
    });
}

subrec_asr_status SUBREC_ASR_CALL subrec_asr_engine_create(const subrec_asr_config *config, subrec_asr_engine **out)
{
    return guarded([&]() -> subrec_asr_status {
        if (out) *out = nullptr;
        if (!out || !config || !validConfig(*config))
            return fail(SUBREC_ASR_E_INVALID_ARGUMENT, "invalid engine configuration");
        auto engine = std::make_unique<subrec_asr_engine>();
        const auto code = engine->load(*config);
        if (code == SUBREC_ASR_OK) *out = engine.release();
        return code;
    });
}

void SUBREC_ASR_CALL subrec_asr_engine_destroy(subrec_asr_engine *engine)
{
    guarded([&] { delete engine; });
}

subrec_asr_status SUBREC_ASR_CALL subrec_asr_engine_accept(subrec_asr_engine *engine, const float *pcm16k,
                                                          size_t count, int64_t first16k)
{
    return guarded([&] {
        if (!engine) return fail(SUBREC_ASR_E_INVALID_ARGUMENT, "null engine");
        return engine->accept(pcm16k, count, first16k);
    });
}

subrec_asr_status SUBREC_ASR_CALL subrec_asr_engine_mark_boundary(subrec_asr_engine *engine, int64_t at16k)
{
    return guarded([&] {
        if (!engine) return fail(SUBREC_ASR_E_INVALID_ARGUMENT, "null engine");
        return engine->seal(true, at16k);
    });
}

subrec_asr_status SUBREC_ASR_CALL subrec_asr_engine_poll(subrec_asr_engine *engine, subrec_asr_result *out,
                                                        int32_t *has_result)
{
    return guarded([&] {
        if (has_result) *has_result = 0;
        if (!engine || !out || !has_result || out->struct_size < sizeof(*out) ||
            (out->text_capacity && !out->text) || (out->words_capacity && !out->words) ||
            (out->word_text_capacity && !out->word_text))
            return fail(SUBREC_ASR_E_INVALID_ARGUMENT, "invalid result buffers");
        return engine->poll(*out, *has_result);
    });
}

subrec_asr_status SUBREC_ASR_CALL subrec_asr_engine_flush(subrec_asr_engine *engine)
{
    return guarded([&] {
        if (!engine) return fail(SUBREC_ASR_E_INVALID_ARGUMENT, "null engine");
        return engine->seal(false);
    });
}

void SUBREC_ASR_CALL subrec_asr_engine_request_cancel(subrec_asr_engine *engine)
{
    guarded([&] { if (engine) engine->requestCancel(); });
}

uint32_t SUBREC_ASR_CALL subrec_asr_last_error(char *buf, uint32_t capacity)
{
    return guarded([&] {
        copyString(buf, capacity, lastError);
        return static_cast<uint32_t>(std::strlen(lastError) + 1);
    });
}
}
