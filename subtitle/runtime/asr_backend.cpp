#include "subtitle/runtime/asr_backend.h"

#include <utility>

namespace subtitle {

DefaultAsrBackendFactory::DefaultAsrBackendFactory(std::filesystem::path engineDir)
    : m_engineDir(std::move(engineDir)) {}

std::unique_ptr<IAsrBackend> DefaultAsrBackendFactory::create(AsrExecutor executor, Status *err)
{
    if (err) {
        *err = Status::error(executor == AsrExecutor::InProcess ? ErrorCode::EngineRuntimeMissing
                                                               : ErrorCode::NotSupported);
    }
    return nullptr;
}

} // namespace subtitle
