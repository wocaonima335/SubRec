#pragma once
// 会话线程管理启动、停止和限时 join；单个 worker 线程负责归档、识别和结果回调。
// 除共享的 tap 外，依赖由会话持有至 join。stats 可从任意线程读取。
// 仅 Windows 尝试降低 worker 优先级。不得在 sink 回调中 join 或析构 worker。

#include "subtitle/runtime/asr_backend.h"
#include "subtitle/subtitle_clock.h"
#include "subtitle/subtitle_error.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <vector>

namespace subtitle {

class AudioTap;
class IAudioArchiveSink;
class ITimelineMapper;

struct LagPolicy {
    int maxLagMs = 8000;
    int keepMs = 2000;
    int feedChunkMs = 200;
    int idleSleepMs = 10;
    int tapEmergencyPercent = 80;
};

struct DroppedRange {
    int64_t begin16k = 0, end16k = 0;
    bool archived = true;
};

struct LiveAsrStats {
    uint64_t blocks = 0, gapSamples = 0, splices = 0;
    uint64_t lagDropEvents = 0, lagDroppedSamples16k = 0, tapEmergencyDrops = 0;
    int64_t received16k = 0, fed16k = 0;
    double lagSec = 0, rtfEwma = 0;
};

// 回调在 worker 线程同步执行，均不得抛出异常。
class IAsrResultSink {
public:
    virtual ~IAsrResultSink() = default;
    virtual void onResults(std::vector<AsrResult> results) = 0;
    virtual void onBoundary(int64_t at16k) = 0;
    virtual void onDropped(DroppedRange range) = 0;
    virtual void onFailed(Status status) = 0;
    virtual void onFinished(int64_t total16k) = 0;
};

class LiveAsrWorker {
public:
    struct Deps {
        std::shared_ptr<AudioTap> tap;
        IAsrBackend *backend = nullptr;
        IAudioArchiveSink *archive = nullptr;
        ITimelineMapper *timeline = nullptr;
        IAsrResultSink *sink = nullptr;
        IClock *clock = nullptr;
        LagPolicy lag;
        BackendConfig request{};
        int tapCapacityMs = 30000;
    };

    explicit LiveAsrWorker(Deps deps);
    ~LiveAsrWorker();
    LiveAsrWorker(const LiveAsrWorker &) = delete;
    LiveAsrWorker &operator=(const LiveAsrWorker &) = delete;

    Status start();
    void requestStop() noexcept;
    bool join(std::chrono::milliseconds timeout);
    LiveAsrStats stats() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace subtitle
