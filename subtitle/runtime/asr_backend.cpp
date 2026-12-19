#include "subtitle/runtime/asr_backend.h"
#include "subtitle/runtime/inprocess_dll_backend.h"

#include <utility>

namespace subtitle {

DefaultAsrBackendFactory::DefaultAsrBackendFactory(std::filesystem::path engineDir)
    : m_engineDir(std::move(engineDir)) {}

std::unique_ptr<IAsrBackend> DefaultAsrBackendFactory::create(AsrExecutor executor, Status *err)
{
    if (executor == AsrExecutor::InProcess) {
#ifdef _WIN32
        const auto dll = m_engineDir / "subrec_asr_engine.dll";
#elif defined(__APPLE__)
        const auto dll = m_engineDir / "libsubrec_asr_engine.dylib";
#else
        const auto dll = m_engineDir / "libsubrec_asr_engine.so";
#endif
        auto backend = std::make_unique<InProcessDllBackend>(dll);
        if (err) *err = Status::success();
        return backend;
    }
    if (err) *err = Status::error(ErrorCode::NotSupported);
    return nullptr;
}

} // namespace subtitle
