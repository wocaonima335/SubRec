#include "subrec_asr_capi.h"
#include "test_framework.h"

#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>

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
