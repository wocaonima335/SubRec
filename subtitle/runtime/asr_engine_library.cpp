#include "subtitle/runtime/asr_engine_library.h"

#include <memory>
#include <type_traits>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace subtitle {

namespace {
Status loadFailure(const std::filesystem::path &path, const std::string &detail)
{
    std::error_code error;
    const bool missing = !std::filesystem::exists(path, error) && !error;
    const auto reason = missing ? "ASR library not found: " : "cannot load ASR library: ";
    return Status::error(ErrorCode::EngineRuntimeMissing, reason + path.u8string() + " (" + detail + ")");
}
}

AsrEngineLibrary &AsrEngineLibrary::instance()
{
    static AsrEngineLibrary library;
    return library;
}

Status AsrEngineLibrary::load(const std::filesystem::path &dll)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_attempted) {
        m_loadStatus = loadOnce(dll);
        m_attempted = true;
    }
    return m_loadStatus;
}

bool AsrEngineLibrary::loaded() const noexcept
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_module != nullptr;
}

const AsrEngineLibrary::Api &AsrEngineLibrary::api() const noexcept
{
    static const Api empty;
    return loaded() ? m_api : empty;
}

Status AsrEngineLibrary::loadOnce(const std::filesystem::path &dll)
try {
    std::error_code error;
    const auto path = std::filesystem::absolute(dll, error);
    if (error || dll.empty()) return Status::error(ErrorCode::EngineRuntimeMissing, "invalid ASR library path");
#ifdef _WIN32
    auto native = path.lexically_normal();
    native.make_preferred();
    DWORD previousMode = 0;
    const auto modeSet = SetThreadErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX, &previousMode);
    auto *handle = LoadLibraryExW(native.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    const auto loadError = handle ? ERROR_SUCCESS : GetLastError();
    if (modeSet) SetThreadErrorMode(previousMode, nullptr);
    if (!handle) return loadFailure(native, "GetLastError=" + std::to_string(loadError));
    std::unique_ptr<void, void (*)(void *)> module(handle, [](void *value) { FreeLibrary(static_cast<HMODULE>(value)); });
    auto symbol = [handle](const char *name) { return GetProcAddress(handle, name); };
#else
    auto *handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        const auto *detail = dlerror();
        return loadFailure(path, detail ? detail : "dlopen failed");
    }
    std::unique_ptr<void, void (*)(void *)> module(handle, [](void *value) { dlclose(value); });
    auto symbol = [handle](const char *name) { return dlsym(handle, name); };
#endif

    Api api;
    const char *missing = nullptr;
    auto bind = [&](auto &function, const char *name) {
        function = reinterpret_cast<std::decay_t<decltype(function)>>(symbol(name));
        if (!function) missing = name;
        return function != nullptr;
    };
    if (!bind(api.getApiVersion, "subrec_asr_get_api_version") ||
        !bind(api.setLogCallback, "subrec_asr_set_log_callback") ||
        !bind(api.create, "subrec_asr_engine_create") || !bind(api.destroy, "subrec_asr_engine_destroy") ||
        !bind(api.accept, "subrec_asr_engine_accept") || !bind(api.markBoundary, "subrec_asr_engine_mark_boundary") ||
        !bind(api.poll, "subrec_asr_engine_poll") || !bind(api.flush, "subrec_asr_engine_flush") ||
        !bind(api.requestCancel, "subrec_asr_engine_request_cancel") || !bind(api.lastError, "subrec_asr_last_error"))
        return Status::error(ErrorCode::EngineSymbolMissing, missing);
    if (api.getApiVersion() != SUBREC_ASR_CAPI_VERSION)
        return Status::error(ErrorCode::EngineSymbolMissing, "ASR C API version mismatch");

    m_api = api;
    m_module = module.release();
    return Status::success();
} catch (const std::bad_alloc &) {
    return Status::error(ErrorCode::OutOfMemory);
} catch (...) {
    return Status::error(ErrorCode::InternalError);
}

}
