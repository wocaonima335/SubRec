#pragma once
// C 包流式适配层，仅 SUBREC_ASR_WITH_SHERPA 构建。
#include "asr_engine.h"
#include <sherpa-onnx/c-api/c-api.h>
#include <atomic>

namespace asrhost {
struct SherpaStreamFiles {
    std::string model, encoder, decoder, joiner, tokens;
};
subtitle::Status resolveSherpaStreamModel(const StreamRequest &, SherpaStreamFiles &);
// 返回结构借用 files 中的字符串，调用 Create 时须保持其生命期。
SherpaOnnxOnlineRecognizerConfig sherpaStreamConfig(const StreamRequest &, const SherpaStreamFiles &);
StreamResult copySherpaStreamResult(const SherpaOnnxOnlineRecognizerResult &, int64_t begin16k,
                                    int64_t upto16k);

// 默认直接调用 C API；无模型测试可替换函数表，验证真实适配器的调用顺序。
struct SherpaStreamApi {
    decltype(&SherpaOnnxCreateOnlineRecognizer) create = &SherpaOnnxCreateOnlineRecognizer;
    decltype(&SherpaOnnxDestroyOnlineRecognizer) destroy = &SherpaOnnxDestroyOnlineRecognizer;
    decltype(&SherpaOnnxCreateOnlineStream) createStream = &SherpaOnnxCreateOnlineStream;
    decltype(&SherpaOnnxDestroyOnlineStream) destroyStream = &SherpaOnnxDestroyOnlineStream;
    decltype(&SherpaOnnxOnlineStreamAcceptWaveform) accept = &SherpaOnnxOnlineStreamAcceptWaveform;
    decltype(&SherpaOnnxIsOnlineStreamReady) ready = &SherpaOnnxIsOnlineStreamReady;
    decltype(&SherpaOnnxDecodeOnlineStream) decode = &SherpaOnnxDecodeOnlineStream;
    decltype(&SherpaOnnxGetOnlineStreamResult) result = &SherpaOnnxGetOnlineStreamResult;
    decltype(&SherpaOnnxDestroyOnlineRecognizerResult) destroyResult = &SherpaOnnxDestroyOnlineRecognizerResult;
    decltype(&SherpaOnnxOnlineStreamIsEndpoint) endpoint = &SherpaOnnxOnlineStreamIsEndpoint;
    decltype(&SherpaOnnxOnlineStreamInputFinished) finish = &SherpaOnnxOnlineStreamInputFinished;
    decltype(&SherpaOnnxOnlineStreamSetOption) setOption = &SherpaOnnxOnlineStreamSetOption;
};

class SherpaStreamEngine final : public IStreamEngine {
public:
    explicit SherpaStreamEngine(SherpaStreamApi api = {});
    subtitle::Status load(const StreamRequest &, std::string *backendUsed) override;
    void begin(int64_t) override;
    void accept(const float *, size_t) override;
    void decodeAvailable() override;
    StreamResult result() const override;
    bool endpoint() const override;
    void inputFinished() override;
    void requestCancel() noexcept override;
private:
    SherpaStreamApi m_api;
    // 析构顺序确保先释放 stream，再释放 recognizer。
    std::unique_ptr<const SherpaOnnxOnlineRecognizer, decltype(SherpaStreamApi::destroy)> m_recognizer;
    std::unique_ptr<const SherpaOnnxOnlineStream, decltype(SherpaStreamApi::destroyStream)> m_stream;
    std::atomic<bool> m_cancelled{false};
    int64_t m_begin = 0, m_upto = 0;
    bool m_paraformer = false, m_finished = false;
};
} // namespace asrhost
