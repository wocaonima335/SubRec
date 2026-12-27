#include "subrec_asr_capi.h"
#include "test_framework.h"

#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <vector>

#ifdef SUBREC_ASR_REAL_ENGINE_TEST
#include "host_runtime.h"
#include "test_paths.h"
#include "wav_builder.h"
#include <sherpa-onnx/c-api/c-api.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <string>
#ifndef _WIN32
#include <dlfcn.h>
#endif

namespace {
namespace fs = std::filesystem;

std::string environment(const char *name, bool required = false)
{
#ifdef _WIN32
    const auto *value = _wgetenv(testpaths::toWide(name).c_str());
    const auto text = value ? fs::path(value).u8string() : std::string{};
#else
    const auto *value = std::getenv(name);
    const std::string text = value ? value : "";
#endif
    CHECK_MSG(!required || !text.empty(), std::string("needs_asr_model: set ") + name);
    return text;
}

fs::path enginePath()
{
    const auto overridePath = environment("SUBREC_ASR_ENGINE_DLL");
    auto path = fs::u8path(overridePath.empty() ? SUBREC_ASR_ENGINE_DLL : overridePath);
    if (overridePath.empty() && !fs::is_regular_file(path)) path = path.filename();
    return fs::absolute(path).lexically_normal().make_preferred();
}

struct RealCapi {
    using Module = std::unique_ptr<void, void (*)(void *)>;
    Module module;

    static Module load(const fs::path &path)
    {
#ifdef _WIN32
        auto *handle = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        const auto error = GetLastError();
        CHECK_MSG(handle, "cannot load " + path.u8string() + ": GetLastError=" + std::to_string(error));
        return Module(handle, [](void *value) { FreeLibrary(static_cast<HMODULE>(value)); });
#else
        auto *handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        CHECK_MSG(handle, dlerror());
        return Module(handle, [](void *value) { dlclose(value); });
#endif
    }

    template<class Function>
    Function symbol(const char *name) const
    {
#ifdef _WIN32
        const auto address = GetProcAddress(static_cast<HMODULE>(module.get()), name);
#else
        const auto address = dlsym(module.get(), name);
#endif
        CHECK_MSG(address, std::string("missing C ABI export: ") + name);
        return reinterpret_cast<Function>(address);
    }

    explicit RealCapi(const fs::path &path) : module(load(path))
    {
        CHECK(symbol<subrec_asr_get_api_version_fn>("subrec_asr_get_api_version")() == SUBREC_ASR_CAPI_VERSION);
    }

    subrec_asr_set_log_callback_fn setLog = symbol<subrec_asr_set_log_callback_fn>("subrec_asr_set_log_callback");
    subrec_asr_engine_create_fn create = symbol<subrec_asr_engine_create_fn>("subrec_asr_engine_create");
    subrec_asr_engine_destroy_fn destroy = symbol<subrec_asr_engine_destroy_fn>("subrec_asr_engine_destroy");
    subrec_asr_engine_accept_fn accept = symbol<subrec_asr_engine_accept_fn>("subrec_asr_engine_accept");
    subrec_asr_engine_mark_boundary_fn boundary = symbol<subrec_asr_engine_mark_boundary_fn>("subrec_asr_engine_mark_boundary");
    subrec_asr_engine_flush_fn flush = symbol<subrec_asr_engine_flush_fn>("subrec_asr_engine_flush");
    subrec_asr_engine_poll_fn poll = symbol<subrec_asr_engine_poll_fn>("subrec_asr_engine_poll");
    subrec_asr_engine_request_cancel_fn cancel = symbol<subrec_asr_engine_request_cancel_fn>("subrec_asr_engine_request_cancel");
    subrec_asr_last_error_fn lastError = symbol<subrec_asr_last_error_fn>("subrec_asr_last_error");

    std::string error() const
    {
        const auto size = lastError(nullptr, 0);
        CHECK(size > 0);
        std::vector<char> bytes(size);
        CHECK(lastError(bytes.data(), size) == size && bytes.back() == '\0');
        return bytes.data();
    }
};

struct TestDirectory {
    fs::path path = fs::temp_directory_path() / ("subrec-capi-" + std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    TestDirectory() { CHECK(fs::create_directory(path)); }
    ~TestDirectory() { std::error_code error; fs::remove_all(path, error); }
};

int setVadEnvironment(const std::string &path)
{
#ifdef _WIN32
    return _wputenv_s(L"SUBREC_ASR_VAD_MODEL", testpaths::toWide(path).c_str());
#else
    return path.empty() ? unsetenv("SUBREC_ASR_VAD_MODEL") : setenv("SUBREC_ASR_VAD_MODEL", path.c_str(), 1);
#endif
}
}

TEST(capi_real_engine_vad_default_missing_reports_dll_path)
{
    TestDirectory directory;
    const auto source = enginePath();
    const auto copy = directory.path / source.filename();
    CHECK(fs::copy_file(source, copy));
    const auto expected = directory.path / "silero_vad.onnx";
    CHECK(!fs::exists(expected));
    struct Restore {
        std::string previous = environment("SUBREC_ASR_VAD_MODEL");
        ~Restore() { setVadEnvironment(previous); }
    } restore;
    auto missingVad = [&](const std::string &overridePath) {
        CHECK(setVadEnvironment(overridePath) == 0);
        RealCapi api(copy);
        subrec_asr_config config{};
        config.struct_size = sizeof(config);
        config.model_dir_utf8 = ".";
        config.vad_model_utf8 = nullptr;
        subrec_asr_engine *engine = nullptr;
        CHECK(api.create(&config, &engine) == SUBREC_ASR_E_VAD_LOAD_FAILED && !engine);
        const auto message = api.error();
        config.vad_model_utf8 = "";
        CHECK(api.create(&config, &engine) == SUBREC_ASR_E_VAD_LOAD_FAILED && !engine);
        CHECK(api.error() == message);
        return message;
    };
    const auto message = missingVad("");
    CHECK_MSG(message.find(expected.u8string()) != std::string::npos, message);
    CHECK(missingVad((directory.path / "override.onnx").u8string()) == message);
}

TEST(capi_sensevoice_growing_wav_keywords_rtf)
{
    const auto modelDir = environment("SUBREC_ASR_MODEL_DIR", true);
    const auto wavPath = environment("SUBREC_ASR_TEST_WAV", true);
    const auto keyword = environment("SUBREC_ASR_TEST_KEYWORD", true);
    const auto vadPath = environment("SUBREC_ASR_VAD_MODEL");
    const auto language = environment("SUBREC_ASR_TEST_LANGUAGE");
    const auto limit = environment("SUBREC_ASR_TEST_MAX_RTF");
    const double maxRtf = limit.empty() ? 1.0 : std::stod(limit);
    CHECK(std::isfinite(maxRtf) && maxRtf > 0);
    std::unique_ptr<const SherpaOnnxWave, decltype(&SherpaOnnxFreeWave)>
        wave(SherpaOnnxReadWave(wavPath.c_str()), &SherpaOnnxFreeWave);
    CHECK_MSG(wave && wave->sample_rate == 16000 && wave->num_samples >= 48000 && wave->num_samples <= 120 * 16000,
              "test WAV must be mono 16 kHz, 3..120 seconds");

    RealCapi api(enginePath());
    subrec_asr_config config{};
    config.struct_size = sizeof(config);
    config.model_dir_utf8 = modelDir.c_str();
    config.vad_model_utf8 = vadPath.empty() ? nullptr : vadPath.c_str();
    config.language = language.empty() ? "zh" : language.c_str();
    config.num_threads = 1;
    config.vad_speech_pad_ms = 150;
    config.vad_max_segment_ms = 10000;
    subrec_asr_engine *handle = nullptr;
    CHECK_MSG(api.create(&config, &handle) == SUBREC_ASR_OK && handle, api.error());
    std::unique_ptr<subrec_asr_engine, subrec_asr_engine_destroy_fn> engine(handle, api.destroy);

    TestDirectory directory;
    const auto spool = directory.path / "growing.wav";
    WavSpoolBuilder header;
    CHECK(header.create(spool.u8string()));
    header.close();
    std::ofstream writer(spool, std::ios::binary | std::ios::app);
    struct Reader : asrhost::SpoolTailReader { ~Reader() { close(); } } reader;
    CHECK(writer && reader.open(spool.u8string()).ok());
    std::string finalText;
    double decodeMs = 0;
    int64_t previousEnd = 0, published = 0;
    std::vector<char> text, wordText;
    std::vector<subrec_asr_word> words;
    auto drain = [&] {
        for (;;) {
            subrec_asr_result result{};
            result.struct_size = sizeof(result);
            result.text = text.data();
            result.text_capacity = static_cast<uint32_t>(text.size());
            result.words = words.data();
            result.words_capacity = static_cast<uint32_t>(words.size());
            result.word_text = wordText.data();
            result.word_text_capacity = static_cast<uint32_t>(wordText.size());
            int32_t available = 0;
            const auto status = api.poll(engine.get(), &result, &available);
            if (status == SUBREC_ASR_E_BUFFER_TOO_SMALL) {
                CHECK(!available && (result.text_length > text.size() || result.words_count > words.size() ||
                                     result.word_text_length > wordText.size()));
                text.resize(result.text_length);
                words.resize(result.words_count);
                wordText.resize(result.word_text_length);
                continue;
            }
            CHECK_MSG(status == SUBREC_ASR_OK, api.error());
            if (!available) return;
            CHECK(result.kind == SUBREC_ASR_RESULT_FINAL && result.begin16k >= previousEnd);
            CHECK(result.end16k > result.begin16k && result.end16k <= published);
            CHECK(result.text_length <= text.size() && result.words_count <= words.size());
            CHECK(result.word_text_length <= wordText.size());
            for (uint32_t index = 0; index < result.words_count; ++index) {
                const auto &word = words[index];
                CHECK(word.begin_ms >= result.begin16k / 16 && word.end_ms <= result.end16k / 16);
                CHECK(word.end_ms >= word.begin_ms && word.text_offset <= result.word_text_length);
                CHECK(word.text_length <= result.word_text_length - word.text_offset);
            }
            if (result.text_length) finalText.append(result.text, result.text_length);
            previousEnd = result.end16k;
            decodeMs += result.decode_ms;
        }
    };
    const int64_t total = wave->num_samples + 16000;
    std::vector<float> pcm;
    while (published < total) {
        const auto next = std::min(total, published + 3200);
        for (auto index = published; index < next; ++index) {
            const float sample = index < wave->num_samples ? wave->samples[index] : 0.f;
            const int value = static_cast<int>(std::clamp(sample, -1.f, 1.f) * 32767);
            writer.put(static_cast<char>(value & 255)).put(static_cast<char>((value >> 8) & 255));
        }
        CHECK(writer.flush());
        reader.setCommitted(next);
        CHECK(reader.read(published, next, pcm).ok());
        CHECK_MSG(api.accept(engine.get(), pcm.data(), pcm.size(), published) == SUBREC_ASR_OK, api.error());
        published = next;
        drain();
    }
    CHECK_MSG(api.flush(engine.get()) == SUBREC_ASR_OK, api.error());
    drain();
    CHECK_MSG(finalText.find(keyword) != std::string::npos, "final keyword missing: " + finalText);
    const double rtf = decodeMs / (wave->num_samples / 16.0);
    std::printf("C ABI SenseVoice final RTF %.3f\n", rtf);
    CHECK(std::isfinite(rtf) && rtf > 0 && rtf < maxRtf);
    CHECK(api.flush(engine.get()) == SUBREC_ASR_OK);
    CHECK(api.accept(engine.get(), pcm.data(), pcm.size(), published) == SUBREC_ASR_E_NOT_READY);
    engine.reset();

    const auto missing = (directory.path / "missing").u8string();
    config.stream_model_dir_utf8 = missing.c_str();
    config.stream_kind = "paraformer";
    bool fallback = false;
    api.setLog([](int32_t, const char *message, void *user) {
        if (std::strstr(message, "stream disabled")) *static_cast<bool *>(user) = true;
    }, &fallback);
    const auto status = api.create(&config, &handle);
    api.setLog(nullptr, nullptr);
    CHECK_MSG(status == SUBREC_ASR_OK && handle, api.error());
    engine.reset(handle);
    CHECK(fallback);
    CHECK(api.accept(engine.get(), wave->samples, static_cast<size_t>(wave->num_samples), 0) == SUBREC_ASR_OK);
    CHECK(api.boundary(engine.get(), wave->num_samples) == SUBREC_ASR_OK);
    previousEnd = 0;
    published = wave->num_samples;
    finalText.clear();
    drain();
    CHECK_MSG(finalText.find(keyword) != std::string::npos, "draft fallback lost final: " + finalText);
    api.cancel(engine.get());
    CHECK(api.accept(engine.get(), pcm.data(), pcm.size(), published) == SUBREC_ASR_E_CANCELLED);
    CHECK(api.flush(engine.get()) == SUBREC_ASR_E_CANCELLED);
    subrec_asr_result result{};
    result.struct_size = sizeof(result);
    int32_t available = -1;
    CHECK(api.poll(engine.get(), &result, &available) == SUBREC_ASR_E_CANCELLED && !available);
    engine.reset();
    config.model_dir_utf8 = missing.c_str();
    CHECK(api.create(&config, &handle) == SUBREC_ASR_E_ENGINE_LOAD_FAILED && !handle);
}

#else

namespace {
using namespace std::chrono_literals;
using Engine = std::unique_ptr<subrec_asr_engine, subrec_asr_engine_destroy_fn>;

subrec_asr_config configuration(const char *language = "zh")
{
    subrec_asr_config config{};
    config.struct_size = sizeof(config);
    config.model_dir_utf8 = ".";
    config.language = language;
    config.num_threads = 1;
    config.vad_threshold = 0.1f;
    config.vad_min_speech_ms = 32;
    config.vad_min_silence_ms = 64;
    config.vad_max_segment_ms = 10000;
    return config;
}

Engine create(const subrec_asr_config &config)
{
    subrec_asr_engine *engine = nullptr;
    CHECK(subrec_asr_engine_create(&config, &engine) == SUBREC_ASR_OK);
    CHECK(engine);
    return Engine(engine, subrec_asr_engine_destroy);
}

std::string lastError()
{
    const auto size = subrec_asr_last_error(nullptr, 0);
    CHECK(size > 0);
    std::vector<char> buffer(size);
    CHECK(subrec_asr_last_error(buffer.data(), size) == size);
    CHECK(buffer.back() == '\0');
    return {buffer.data(), size - 1};
}

void SUBREC_ASR_CALL signalDecode(int32_t, const char *message, void *user)
{
    if (std::strcmp(message, "fake decode started") == 0)
        static_cast<std::promise<void> *>(user)->set_value();
}
}

TEST(capi_buffer_too_small_keeps_result_queued)
{
    CHECK(subrec_asr_get_api_version() == 1u);
    auto config = configuration();
    config.stream_model_dir_utf8 = "";
    auto engine = create(config);
    const std::vector<float> speech(16000, 0.8f);
    CHECK(subrec_asr_engine_accept(engine.get(), speech.data(), speech.size(), 16000) == 0);
    CHECK(subrec_asr_engine_mark_boundary(engine.get(), 32000) == 0);
    CHECK(subrec_asr_engine_accept(engine.get(), speech.data(), speech.size(), 48000) == 0);
    CHECK(subrec_asr_engine_flush(engine.get()) == 0);

    subrec_asr_result result{};
    result.struct_size = sizeof(result);
    int32_t available = -1;
    const std::string expected = "第0段";
    auto tooSmall = [&] {
        CHECK(subrec_asr_engine_poll(engine.get(), &result, &available) == 9001);
        CHECK(available == 0);
        CHECK(result.text_length == expected.size());
        CHECK(result.words_count == 3 && result.word_text_length == expected.size());
    };
    tooSmall();
    std::vector<char> text(result.text_length), wordText(result.word_text_length);
    std::vector<subrec_asr_word> words(result.words_count);
    result.text = text.data();
    result.words = words.data();
    result.word_text = wordText.data();
    result.text_capacity = result.text_length;
    result.words_capacity = result.words_count;
    result.word_text_capacity = result.word_text_length;
    for (auto *capacity : {&result.text_capacity, &result.words_capacity, &result.word_text_capacity}) {
        --*capacity;
        tooSmall();
        ++*capacity;
    }
    CHECK(subrec_asr_engine_poll(engine.get(), &result, &available) == 0 && available == 1);
    CHECK(result.kind == SUBREC_ASR_RESULT_FINAL && result.forced_cut == 1);
    CHECK(result.begin16k == 16000 && result.end16k == 32000);
    CHECK(std::string(result.text, result.text_length) == expected);
    CHECK(std::string(result.language) == "zh");
    CHECK(words.front().begin_ms == 1000 && words.back().end_ms == 2000);
    std::string joined;
    for (const auto &word : words) {
        CHECK(word.text_offset == joined.size() && word.text_length <= wordText.size() - joined.size());
        CHECK(word.prob < 0 && word.end_ms >= word.begin_ms);
        joined.append(wordText.data() + word.text_offset, word.text_length);
    }
    CHECK(joined == expected);
    CHECK(subrec_asr_engine_poll(engine.get(), &result, &available) == 0 && available == 1);
    CHECK(std::string(result.text, result.text_length) == "第1段" && !result.forced_cut);
    CHECK(result.begin16k == 48000 && result.end16k == 64000);
    CHECK(subrec_asr_engine_poll(engine.get(), &result, &available) == 0 && !available);
}

TEST(capi_rolling_drafts_settle_clauses)
{
    auto config = configuration("fake:clause");
    config.stream_kind = "rolling"; // no stream model directory
    auto engine = create(config);
    struct Item { int32_t kind; int64_t utt, begin, end; int32_t forced; std::string text; };
    std::vector<Item> items;
    char text[256], wordText[256];
    subrec_asr_word words[64];
    const std::vector<float> speech(3200, 0.8f), silence(3200, 0.f);
    int64_t at = 0;
    auto feed = [&](const std::vector<float> &pcm, int blocks) {
        for (int i = 0; i < blocks; ++i, at += int64_t(pcm.size())) {
            CHECK(subrec_asr_engine_accept(engine.get(), pcm.data(), pcm.size(), at) == 0);
            for (;;) {
                subrec_asr_result result{};
                result.struct_size = sizeof(result);
                result.text = text; result.text_capacity = sizeof(text);
                result.words = words; result.words_capacity = 64;
                result.word_text = wordText; result.word_text_capacity = sizeof(wordText);
                int32_t available = 0;
                CHECK(subrec_asr_engine_poll(engine.get(), &result, &available) == 0);
                if (!available) break;
                items.push_back({result.kind, result.utt, result.begin16k, result.end16k, result.forced_cut,
                                 std::string(result.text, result.text_length)});
            }
        }
    };
    feed(speech, 25); // 5 s of speech: one character per 250 ms, the first clause ends at 2.25 s
    size_t clause = 0;
    while (clause < items.size() && items[clause].kind != SUBREC_ASR_RESULT_FINAL) ++clause;
    CHECK(clause > 1 && clause + 1 < items.size());
    for (size_t i = 0; i < clause; ++i) {
        CHECK(items[i].utt == 0 && !items[i].text.empty());
        CHECK(!i || items[i].text.compare(0, items[i - 1].text.size(), items[i - 1].text) == 0);
        CHECK(items[i].text.compare(items[i].text.size() - 3, 3, "，") != 0); // an open draft has no closing mark
    }
    CHECK(items[clause].text == "一二三四五六七八，" && !items[clause].forced);
    // The rest of the sentence goes on as the next draft, exactly where the clause ended.
    CHECK(items[clause + 1].kind == SUBREC_ASR_RESULT_STREAM && items[clause + 1].utt == 1);
    CHECK(items[clause + 1].begin == items[clause].end);
    CHECK(items[clause].end > 32000 && items[clause].end < 40000);

    const auto before = items.size();
    feed(silence, 5); // the sentence closes: a final for what is left, no draft after it
    CHECK(items.size() > before && items.back().kind == SUBREC_ASR_RESULT_FINAL);
    int64_t through = 0;
    for (const auto &item : items) {
        if (item.kind != SUBREC_ASR_RESULT_FINAL) continue;
        CHECK(item.begin >= through && item.end > item.begin); // finals never overlap
        through = item.end;
    }
}

namespace {
struct Rolled { int32_t kind; int64_t begin, end; int32_t forced; std::string text; };
// Feeds 200 ms blocks of a constant level; the fake detector hears speech from 0.1 on.
struct Rolling {
    Engine engine;
    int64_t at = 0;
    std::vector<Rolled> items;
    explicit Rolling(const char *language) : engine(nullptr, subrec_asr_engine_destroy)
    {
        auto config = configuration(language);
        config.stream_kind = "rolling";
        engine = create(config);
    }
    void drain()
    {
        std::vector<char> text(1024), wordText(1024);
        std::vector<subrec_asr_word> words(256);
        for (;;) {
            subrec_asr_result result{};
            result.struct_size = sizeof(result);
            result.text = text.data(); result.text_capacity = text.size();
            result.words = words.data(); result.words_capacity = words.size();
            result.word_text = wordText.data(); result.word_text_capacity = wordText.size();
            int32_t available = 0;
            CHECK(subrec_asr_engine_poll(engine.get(), &result, &available) == 0);
            if (!available) return;
            items.push_back({result.kind, result.begin16k, result.end16k, result.forced_cut,
                             std::string(result.text, result.text_length)});
        }
    }
    void feed(float level, int milliseconds)
    {
        const std::vector<float> pcm(3200, level);
        for (int i = 0; i < milliseconds / 200; ++i, at += 3200) {
            CHECK(subrec_asr_engine_accept(engine.get(), pcm.data(), pcm.size(), at) == 0);
            drain();
        }
    }
    void flush() { CHECK(subrec_asr_engine_flush(engine.get()) == 0); drain(); }
    std::vector<Rolled> finals() const
    {
        std::vector<Rolled> result;
        int64_t through = 0;
        for (const auto &item : items) {
            if (item.kind != SUBREC_ASR_RESULT_FINAL) continue;
            CHECK(item.begin >= through && item.end > item.begin); // finals never overlap
            through = item.end;
            result.push_back(item);
        }
        return result;
    }
};
}

TEST(capi_rolling_never_cuts_inside_a_number)
{
    Rolling rolling("fake:decimal");
    rolling.feed(0.8f, 8000);
    rolling.feed(0.f, 1000);
    const auto finals = rolling.finals();
    CHECK(!finals.empty());
    CHECK(finals.front().text == "你要知道他的身高有1.94米下半场过半，");
}

TEST(capi_rolling_cuts_long_speech_at_marks_of_unstable_text)
{
    Rolling rolling("fake:wobble"); // no two passes read the same words; a comma every 2.25 s
    rolling.feed(0.8f, 30000);
    rolling.flush();
    const auto finals = rolling.finals();
    CHECK(finals.size() >= 4);
    for (size_t i = 0; i + 1 < finals.size(); ++i) {
        CHECK(!finals[i].forced && finals[i].end - finals[i].begin < 8000 * 16);
        CHECK(finals[i].text.compare(finals[i].text.size() - 3, 3, "，") == 0);
    }
}

TEST(capi_rolling_hears_singing_the_detector_misses)
{
    constexpr float music = 0.05f; // far below the detector, far above silence
    Rolling rolling("fake:song");
    rolling.feed(0.f, 4000);
    CHECK(rolling.items.empty()); // silence is not worth listening to
    rolling.feed(music, 4000);
    CHECK(!rolling.items.empty() && rolling.items.front().kind == SUBREC_ASR_RESULT_STREAM);
    CHECK(rolling.items.front().begin >= 4000 * 16 - 4800);
    rolling.feed(0.f, 1200); // a rest: the next line starts after it
    rolling.feed(music, 4000);
    rolling.feed(0.f, 3000); // the voice stops: the line is finished without a flush
    const auto finals = rolling.finals();
    CHECK(finals.size() == 2);
    CHECK(finals[0].text == "七八九十一二三四五六七八九十一二"); // 4.0 .. 8.0 s
    CHECK(finals[0].end >= 8000 * 16 && finals[0].end <= 9200 * 16);
    CHECK(!finals[0].forced && !finals[1].forced);
    const auto count = rolling.items.size();
    rolling.feed(0.f, 6000);
    rolling.flush();
    CHECK(rolling.items.size() == count);
}

TEST(capi_rolling_keeps_a_slow_song_line_whole)
{
    Rolling rolling("fake:song");
    rolling.feed(0.f, 4000);
    for (int i = 0; i < 4; ++i) { // three characters, a rest of 1.2 s, three more ...
        rolling.feed(0.05f, 600);
        rolling.feed(0.f, 1000);
    }
    rolling.feed(0.f, 3000);
    const auto finals = rolling.finals();
    CHECK(finals.size() == 2); // six characters and a rest that stands out end the first line
    for (const auto &line : finals) CHECK(!line.forced && line.text.size() >= 6 * 3);
}

TEST(capi_rolling_does_not_end_a_sung_line_at_an_early_mark)
{
    Rolling rolling("fake:lyric");
    rolling.feed(0.f, 4000);
    rolling.feed(0.05f, 7000);
    rolling.feed(0.f, 3000);
    const auto finals = rolling.finals();
    CHECK(!finals.empty());
    CHECK(finals.front().text == "七八九十，二三四五六七八九十一二，");
}

TEST(capi_rolling_stays_quiet_on_music_without_words)
{
    Rolling rolling("fake:hum"); // two or three characters in the five seconds it listens to
    rolling.feed(0.05f, 30000);
    rolling.flush();
    CHECK(rolling.items.empty());
}

TEST(capi_vad_max_segment_rejects_small_value)
{
    auto config = configuration();
    config.vad_max_segment_ms = 32;
    subrec_asr_engine *engine = nullptr;
    CHECK(subrec_asr_engine_create(&config, &engine) == SUBREC_ASR_E_INVALID_ARGUMENT);
    CHECK(!engine);
}

TEST(capi_exception_becomes_status)
{
    auto config = configuration("fake:throw");
    subrec_asr_engine *invalid = nullptr;
    CHECK(subrec_asr_engine_create(nullptr, &invalid) == 101 && !invalid);
    CHECK(subrec_asr_engine_create(&config, nullptr) == 101);
    --config.struct_size;
    CHECK(subrec_asr_engine_create(&config, &invalid) == 101 && !invalid);
    ++config.struct_size;
    auto badStream = config;
    badStream.stream_model_dir_utf8 = ".";
    badStream.stream_kind = "unknown";
    CHECK(subrec_asr_engine_create(&badStream, &invalid) == 101 && !invalid);
    auto engine = create(config);
    subrec_asr_result result{};
    int32_t available = -1;
    CHECK(subrec_asr_engine_poll(engine.get(), &result, &available) == 101 && !available);
    result.struct_size = sizeof(result);
    result.text_capacity = 1;
    CHECK(subrec_asr_engine_poll(engine.get(), &result, &available) == 101);
    CHECK(subrec_asr_engine_poll(engine.get(), &result, nullptr) == 101);
    CHECK(subrec_asr_engine_accept(engine.get(), nullptr, 1, 0) == 101);
    CHECK(subrec_asr_engine_mark_boundary(engine.get(), -1) == 101);
    std::vector<float> pcm(4096, 0.8f);
    pcm.resize(6144, 0.f);
    CHECK(subrec_asr_engine_accept(engine.get(), pcm.data(), pcm.size(), 0) == 106);
    const auto error = lastError();
    CHECK(error == "fake decode exception");
    char truncated[5]{};
    CHECK(subrec_asr_last_error(truncated, sizeof(truncated)) == error.size() + 1);
    CHECK(std::string(truncated) == "fake");
    auto other = std::async(std::launch::async, [] {
        CHECK(subrec_asr_engine_flush(nullptr) == 101);
        return lastError();
    });
    CHECK(other.get() != error && lastError() == error);
}

TEST(capi_bad_alloc_is_105)
{
    auto engine = create(configuration("fake:bad_alloc"));
    const std::vector<float> pcm(3200, 0.8f);
    CHECK(subrec_asr_engine_accept(engine.get(), pcm.data(), pcm.size(), 0) == 0);
    CHECK(subrec_asr_engine_flush(engine.get()) == 105);
    CHECK(lastError() == "out of memory");
}

TEST(capi_cancel_from_other_thread)
{
    auto engine = create(configuration("fake:slow"));
    std::promise<void> started;
    auto signal = started.get_future();
    subrec_asr_set_log_callback(signalDecode, &started);
    auto decode = std::async(std::launch::async, [&] {
        std::vector<float> pcm(16000, 0.8f);
        pcm.resize(20000, 0.f);
        return subrec_asr_engine_accept(engine.get(), pcm.data(), pcm.size(), 0);
    });
    const auto entered = signal.wait_for(3s);
    subrec_asr_engine_request_cancel(engine.get());
    const auto finished = decode.wait_for(2s);
    subrec_asr_set_log_callback(nullptr, nullptr);
    CHECK(entered == std::future_status::ready && finished == std::future_status::ready);
    CHECK(decode.get() == 102);
}

TEST(capi_utf8_model_path)
{
    namespace fs = std::filesystem;
    const auto unique = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const auto dir = fs::temp_directory_path() / fs::u8path("中文模型 [字幕] #+%-" + unique);
    CHECK(fs::create_directory(dir));
    struct Cleanup {
        fs::path path;
        ~Cleanup() { std::error_code error; fs::remove_all(path, error); }
    } cleanup{dir};
    const auto tokens = dir / "tokens.txt";
    CHECK(std::ofstream(tokens) << "字幕");
    auto config = configuration();
    for (const auto &bad : {tokens, dir / fs::u8path("不存在")}) {
        const auto path = bad.u8string();
        config.model_dir_utf8 = path.c_str();
        subrec_asr_engine *engine = nullptr;
        CHECK(subrec_asr_engine_create(&config, &engine) == 303 && !engine);
    }
    const auto path = dir.u8string();
    config.model_dir_utf8 = path.c_str();
    auto engine = create(config);
    const std::vector<float> pcm(3200, 0.8f);
    CHECK(subrec_asr_engine_accept(engine.get(), pcm.data(), pcm.size(), 0) == 0);
    CHECK(subrec_asr_engine_flush(engine.get()) == 0);
    subrec_asr_result result{};
    result.struct_size = sizeof(result);
    int32_t available = 0;
    CHECK(subrec_asr_engine_poll(engine.get(), &result, &available) == 9001 && result.text_length > 0);
}
#endif
