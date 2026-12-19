#pragma once

#include "subtitle/runtime/asr_backend.h"
#include "subtitle/runtime/asr_engine_library.h"

#include <atomic>

namespace subtitle {

class InProcessDllBackend final : public IAsrBackend {
public:
    explicit InProcessDllBackend(std::filesystem::path dll, AsrEngineLibrary &library = AsrEngineLibrary::instance());
    ~InProcessDllBackend() override;

    Status open(const EngineRequest &request, AsrBackendInfo *info) override;
    Status accept(const float *pcm16k, size_t count, int64_t first16k) override;
    Status markBoundary(int64_t at16k) override;
    Status poll(std::vector<AsrResult> &out) override;
    Status flush(std::vector<AsrResult> &out) override;
    void requestCancel() noexcept override;
    void close() noexcept override;

private:
    Status fromCapi(subrec_asr_status code) const;
    Status append(const subrec_asr_result &result, std::vector<AsrResult> &out) const;

    std::filesystem::path m_dll;
    AsrEngineLibrary &m_library;
    AsrEngineLibrary::Api m_api;
    // 原子只用于 open 与 requestCancel 之间的句柄发布；requestCancel 不得与 close 或析构并发。
    std::atomic<subrec_asr_engine *> m_engine{nullptr};
    std::atomic<bool> m_cancelRequested{false};
    std::vector<char> m_text, m_wordText;
    std::vector<subrec_asr_word> m_words;
};

}
