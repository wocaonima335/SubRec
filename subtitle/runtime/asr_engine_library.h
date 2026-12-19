#pragma once

#include "subtitle/subtitle_error.h"
#include "tools/asr_host/capi/subrec_asr_capi.h"

#include <filesystem>
#include <mutex>

namespace subtitle {

class AsrEngineLibrary {
public:
    struct Api {
        subrec_asr_get_api_version_fn getApiVersion = nullptr;
        subrec_asr_set_log_callback_fn setLogCallback = nullptr;
        subrec_asr_engine_create_fn create = nullptr;
        subrec_asr_engine_destroy_fn destroy = nullptr;
        subrec_asr_engine_accept_fn accept = nullptr;
        subrec_asr_engine_mark_boundary_fn markBoundary = nullptr;
        subrec_asr_engine_poll_fn poll = nullptr;
        subrec_asr_engine_flush_fn flush = nullptr;
        subrec_asr_engine_request_cancel_fn requestCancel = nullptr;
        subrec_asr_last_error_fn lastError = nullptr;
    };

    static AsrEngineLibrary &instance();
    static AsrEngineLibrary isolated() { return AsrEngineLibrary(); }
    Status load(const std::filesystem::path &dll);
    bool loaded() const noexcept;
    const Api &api() const noexcept;

private:
    AsrEngineLibrary() = default;
    Status loadOnce(const std::filesystem::path &dll);

    mutable std::mutex m_mutex;
    void *m_module = nullptr;
    Api m_api;
    Status m_loadStatus = Status::error(ErrorCode::NotReady);
    bool m_attempted = false;
};

}
