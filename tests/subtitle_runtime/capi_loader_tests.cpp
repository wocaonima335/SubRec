#include "../asr_host/test_framework.h"
#include "subtitle/runtime/inprocess_dll_backend.h"

#include <chrono>
#include <cstring>
#include <future>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__)
#include <dlfcn.h>
#endif

using namespace subtitle;
using namespace std::chrono_literals;

namespace {
const auto fakeDll = std::filesystem::u8path(FAKE_DLL);

void checkRejected(const std::filesystem::path &path, ErrorCode expected, const std::string &detail)
{
    auto library = AsrEngineLibrary::isolated();
    CHECK(!library.loaded());
#ifdef _WIN32
    const auto previousMode = GetThreadErrorMode();
#endif
    const auto status = library.load(path);
#ifdef _WIN32
    CHECK(GetThreadErrorMode() == previousMode);
    if (expected == ErrorCode::EngineRuntimeMissing) CHECK(status.message.find("GetLastError=") != std::string::npos);
#endif
    CHECK_MSG(status.code == expected && status.message.find(detail) != std::string::npos, status.message);
    if (expected == ErrorCode::EngineRuntimeMissing)
        CHECK(status.message.find(path.filename().u8string()) != std::string::npos);
    CHECK(!library.loaded() && !library.api().create && !library.api().getApiVersion);
    CHECK(library.load(fakeDll).code == expected);
    auto valid = AsrEngineLibrary::isolated();
    auto parallel = std::async(std::launch::async, [&] { return valid.load(fakeDll); });
    CHECK(valid.load(fakeDll).ok() && parallel.get().ok());
    CHECK(valid.loaded() && valid.api().getApiVersion() == SUBREC_ASR_CAPI_VERSION);
    CHECK(valid.load(path).ok());
}

EngineRequest requestForFake()
{
    EngineRequest request;
    request.modelDir = std::filesystem::current_path();
    request.vad = {0.1f, 32, 64, 0, 10000};
    return request;
}

void checkFinals(InProcessDllBackend &backend)
{
    auto request = requestForFake();
    AsrBackendInfo info;
    std::vector<AsrResult> results(1);
    results.front().text = "previous";
    CHECK(backend.poll(results).code == ErrorCode::NotReady);
    CHECK(backend.open(request, &info).ok());
    CHECK(info.executor == "inproc" && info.backendUsed == "cpu");
    CHECK(info.capiVersion == 1 && !info.engineVersion.empty());
    CHECK(backend.open(request, nullptr).code == ErrorCode::NotReady);

    std::vector<float> speech(8192, 0.8f);
    CHECK(backend.accept(speech.data(), 3100, 0).ok());
    CHECK(backend.accept(speech.data(), 1, 3200).code == ErrorCode::InvalidArgument);
    CHECK(backend.accept(speech.data() + 3100, speech.size() - 3100, 3100).ok());
    CHECK(backend.poll(results).ok() && results.size() == 1);
    CHECK(backend.markBoundary(16384).ok());
    speech.resize(10240, 0.f);
    CHECK(backend.accept(speech.data(), speech.size(), 16384).ok());
    CHECK(backend.poll(results).ok() && results.size() == 3);
    CHECK(results[0].text == "previous");
    CHECK(results[1].kind == AsrResultKind::Final && results[1].text == "第0段" && results[1].forcedCut);
    CHECK(results[1].begin16k == 0 && results[1].end16k == 8192);
    CHECK(results[2].kind == AsrResultKind::Final && results[2].text == "第1段" && !results[2].forcedCut);
    CHECK(results[2].begin16k == 16384 && results[2].end16k == 24576);
    CHECK(results[2].language == "zh" && results[2].decodeMs >= 0);
    const auto &words = results[2].words;
    CHECK(words.size() == 3 && words[0].text == "第" && words[1].text == "1" && words[2].text == "段");
    CHECK(words.front().beginMs == 1024 && words.back().endMs == 1536 && words[1].prob < 0);

    CHECK(backend.accept(speech.data(), 3200, 26624).ok());
    CHECK(backend.flush(results).ok() && results.size() == 4);
    CHECK(results.back().text == "第2段" && results.back().end16k == 29824 && !results.back().forcedCut);
    CHECK(backend.flush(results).ok() && results.size() == 4);
    backend.close();
    backend.close();
    CHECK(backend.flush(results).code == ErrorCode::NotReady);

    request.vad.maxSegmentMs = 100;
    request.stream.emplace();
    CHECK(backend.open(request, nullptr).ok());
    CHECK(backend.accept(speech.data(), 4200, 0).ok());
    results.clear();
    CHECK(backend.flush(results).ok() && results.size() == 3);
    CHECK(results[0].forcedCut && results[0].end16k == 1600);
    CHECK(results[1].forcedCut && results[1].begin16k == 1600 && results[1].end16k == 3200);
    CHECK(!results[2].forcedCut && results[2].begin16k == 3200 && results[2].end16k == 4200);
    backend.close();
}

void checkDrafts(InProcessDllBackend &backend)
{
    auto request = requestForFake();
    auto &stream = request.stream.emplace();
    stream.modelDir = request.modelDir;
    stream.kind = "paraformer";
    stream.endpoint.rule3MaxMs = 300;
    CHECK(backend.open(request, nullptr).ok());
    const std::vector<float> pcm(3200, 0.8f);
    std::vector<AsrResult> results;
    CHECK(backend.accept(pcm.data(), pcm.size(), 0).ok());
    CHECK(backend.poll(results).ok() && results.size() == 1);
    CHECK(results[0].kind == AsrResultKind::Stream && !results[0].endpoint && results[0].text == "流");
    CHECK(backend.accept(pcm.data(), pcm.size(), 3200).ok());
    CHECK(backend.markBoundary(6400).ok());
    CHECK(backend.poll(results).ok() && results.size() == 3);
    CHECK(results[1].utt == 0 && results[1].endpoint && results[1].text == "流式");
    CHECK(results[1].end16k == 6400 && results[1].words.size() == 2);
    CHECK(results[2].kind == AsrResultKind::Final && results[2].forcedCut);
    CHECK(backend.accept(pcm.data(), pcm.size(), 16000).ok());
    CHECK(backend.flush(results).ok() && results.size() == 6);
    CHECK(results[3].utt == 1 && !results[3].endpoint && results[3].begin16k == 16000);
    CHECK(results[4].utt == 1 && results[4].endpoint && results[4].end16k == 19200);
    CHECK(results[4].words.size() == 1 && results[4].words.front().beginMs == 1000);
    CHECK(results[5].kind == AsrResultKind::Final && results[5].text == "第1段" && !results[5].forcedCut);
    backend.close();
}

struct WorkerGate {
    const char *message;
    std::promise<void> entered, resume;
    bool timedOut = false;
};

void SUBREC_ASR_CALL pauseWorker(int32_t, const char *message, void *user)
{
    auto &gate = *static_cast<WorkerGate *>(user);
    if (std::strcmp(message, gate.message) != 0) return;
    gate.entered.set_value();
    gate.timedOut = gate.resume.get_future().wait_for(3s) != std::future_status::ready;
}

void checkNonBlockingCancel(InProcessDllBackend &backend, const AsrEngineLibrary::Api &api, bool duringOpen)
{
    WorkerGate gate{};
    gate.message = duringOpen ? "ASR engine ready" : "fake decode started";
    api.setLogCallback(pauseWorker, &gate);
    auto worker = std::async(std::launch::async, [&] {
        auto request = requestForFake();
        request.language = "fake:slow";
        auto status = backend.open(request, nullptr);
        if (!status.ok() || duringOpen) return status;
        const std::vector<float> pcm(3200, 0.8f);
        CHECK(backend.accept(pcm.data(), pcm.size(), 0).ok());
        std::vector<AsrResult> results;
        return backend.flush(results);
    });
    const auto entered = gate.entered.get_future().wait_for(3s);
    backend.requestCancel();
    gate.resume.set_value();
    const auto status = worker.get();
    api.setLogCallback(nullptr, nullptr);
    backend.close();
    CHECK(entered == std::future_status::ready && !gate.timedOut);
    CHECK(status.code == ErrorCode::Cancelled);
}
}

TEST(capi_version_mismatch_is_302)
{
    checkRejected(std::filesystem::u8path(WRONG_VERSION_DLL), ErrorCode::EngineSymbolMissing, "version mismatch");
}

TEST(capi_missing_dll_is_301)
{
    checkRejected(fakeDll.parent_path() / "no-such-asr-engine.dll", ErrorCode::EngineRuntimeMissing, "ASR library not found");
}

#ifdef _WIN32
TEST(capi_missing_sibling_dependency_is_301)
{
    namespace fs = std::filesystem;
    const auto directory = fs::temp_directory_path()
        / ("subrec-capi-missing-sibling-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    CHECK(fs::create_directory(directory));
    struct Cleanup {
        fs::path path;
        ~Cleanup() { std::error_code error; fs::remove_all(path, error); }
    } cleanup{directory};

    const auto source = fs::u8path(SIBLING_DLL);
    const auto copied = directory / source.filename();
    CHECK(fs::copy_file(source, copied));
    const auto dependency = fs::u8path(SIBLING_DEPENDENCY_NAME);
    CHECK(!fs::exists(directory / dependency));
    CHECK(!GetModuleHandleW(dependency.c_str()));
    CHECK(!SearchPathW(nullptr, dependency.c_str(), nullptr, 0, nullptr, nullptr));

    auto library = AsrEngineLibrary::isolated();
    const auto status = library.load(copied);
    CHECK_MSG(status.code == ErrorCode::EngineRuntimeMissing, status.message);
    CHECK_MSG(status.message.find("cannot load") != std::string::npos, status.message);
    CHECK_MSG(status.message.find("GetLastError=126") != std::string::npos, status.message);
    CHECK(!library.loaded());
}

TEST(capi_altered_search_path_resolves_sibling_dependency)
{
    const std::filesystem::path path = std::filesystem::u8path(SIBLING_DLL).generic_wstring();
    const auto dependency = std::filesystem::u8path(SIBLING_DEPENDENCY_NAME);
    CHECK(path.is_absolute() && path.native().find(L'/') != std::wstring::npos);
    CHECK(path.native().find(L'\\') == std::wstring::npos);
    CHECK(std::filesystem::is_regular_file(path.parent_path() / dependency));
    CHECK(!GetModuleHandleW(dependency.c_str()));
    CHECK(!SearchPathW(nullptr, dependency.c_str(), nullptr, 0, nullptr, nullptr));

    auto library = AsrEngineLibrary::isolated();
    const auto previousMode = GetThreadErrorMode();
    const auto status = library.load(path);
    CHECK(GetThreadErrorMode() == previousMode);
    CHECK_MSG(status.ok(), status.message);
    CHECK(library.loaded() && library.api().getApiVersion() == SUBREC_ASR_CAPI_VERSION);
    CHECK(GetModuleHandleW(dependency.c_str()));
}
#elif defined(__linux__)
TEST(capi_load_failure_includes_dlerror)
{
    const auto directory = std::filesystem::current_path();
    CHECK(!dlopen(directory.c_str(), RTLD_NOW | RTLD_LOCAL));
    const auto *detail = dlerror();
    CHECK(detail && *detail);
    checkRejected(directory, ErrorCode::EngineRuntimeMissing, detail);
}
#endif

TEST(capi_missing_symbol_is_302)
{
    checkRejected(std::filesystem::u8path(MISSING_SYMBOL_DLL), ErrorCode::EngineSymbolMissing, "subrec_asr_last_error");
}

TEST(inproc_backend_roundtrip_fake_dll)
{
    DefaultAsrBackendFactory factory(fakeDll.parent_path());
    Status status;
    CHECK(!factory.create(AsrExecutor::ChildProcess, &status) && status.code == ErrorCode::NotSupported);
    auto created = factory.create(AsrExecutor::InProcess, &status);
    CHECK(status.ok() && dynamic_cast<InProcessDllBackend *>(created.get()));
    auto library = AsrEngineLibrary::isolated();
    InProcessDllBackend backend(fakeDll, library);
    checkFinals(backend);
    checkDrafts(backend);
    checkNonBlockingCancel(backend, library.api(), true);
    checkNonBlockingCancel(backend, library.api(), false);
    CHECK(!AsrEngineLibrary::instance().loaded());
}
