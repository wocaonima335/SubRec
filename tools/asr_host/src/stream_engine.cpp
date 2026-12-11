// C 包内部流式工厂，与现有离线工厂及协议入口独立。
#include "asr_engine.h"
#include "engine_fake_stream.h"
#if defined(SUBREC_ASR_HAS_SHERPA)
#include "engine_sherpa_stream.h"
#endif

namespace asrhost {
std::unique_ptr<IStreamEngine> createStreamEngine(const std::string &id,
                                                 const std::string &options,
                                                 subtitle::Status *err)
{
    if (id == "fake") return createFakeStreamEngine(options, err);
#if defined(SUBREC_ASR_HAS_SHERPA)
    if (id == "sherpa-onnx") {
        if (err) *err = {};
        return std::make_unique<SherpaStreamEngine>();
    }
#endif
    if (err) *err = subtitle::Status::error(id == "sherpa-onnx" ? subtitle::ErrorCode::NotSupported
                                                                            : subtitle::ErrorCode::EngineUnknown,
                                           "stream engine unavailable: " + id);
    return nullptr;
}
} // namespace asrhost
