#pragma once
// 识别执行与隔离接口。除任意线程可调用的 requestCancel 外，后端由 LiveAsrWorker 串行调用。
// requestCancel 可与 open/accept/markBoundary/poll/flush 并发；调用方保证不与 close 并发，也不在 close 后调用。
// worker 持有自身互斥锁时调用 requestCancel；实现必须非阻塞、不回调、不抛异常，
// 不得等待 worker 线程，也不得获取可能被 worker 持有的阻塞锁。

#include "subtitle/subtitle_error.h"
#include "subtitle/subtitle_types.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace subtitle {

enum class AsrExecutor { InProcess, ChildProcess, Fake };
enum class AsrResultKind { Final, Stream };

struct AsrResult {
    AsrResultKind kind = AsrResultKind::Final;
    int64_t begin16k = 0, end16k = 0;
    std::string text, language, emotion, event;
    std::vector<Word> words;
    int64_t utt = 0;
    bool endpoint = false;
    bool forcedCut = false;
    float decodeMs = 0.f;
};

using BackendConfig = EngineRequest;
using BackendEvent = AsrResult;

struct AsrBackendInfo {
    std::string executor;
    std::string backendUsed;
    std::string engineVersion;
    uint32_t capiVersion = 0;
};

class IAsrBackend {
public:
    virtual ~IAsrBackend() = default;
    virtual Status open(const EngineRequest &, AsrBackendInfo *info) = 0;
    virtual Status accept(const float *pcm16k, size_t n, int64_t first16k) = 0;
    virtual Status markBoundary(int64_t at16k) = 0;
    virtual Status poll(std::vector<AsrResult> &out) = 0;
    virtual Status flush(std::vector<AsrResult> &out) = 0;
    virtual void requestCancel() noexcept = 0;
    virtual void close() noexcept = 0;
};

class AsrBackendFactory {
public:
    virtual ~AsrBackendFactory() = default;
    virtual std::unique_ptr<IAsrBackend> create(AsrExecutor, Status *err) = 0;
};

class DefaultAsrBackendFactory final : public AsrBackendFactory {
public:
    explicit DefaultAsrBackendFactory(std::filesystem::path engineDir);
    std::unique_ptr<IAsrBackend> create(AsrExecutor, Status *err) override;

private:
    std::filesystem::path m_engineDir;
};

} // namespace subtitle
