#pragma once
// 实时稿写出后由会话询问 accepts；仅接受的任务在后台线程执行 run。

#include "subtitle/runtime/live_asr_worker.h"
#include "subtitle/subtitle_error.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <vector>

namespace subtitle {

class SubtitleDocument;

struct FinalizeContext {
    std::filesystem::path mp4, srt, archiveWav;
    std::vector<DroppedRange> dropped;
    std::vector<int64_t> boundaries16k;
    int64_t total16k = 0;
    bool mp4Finalized = false;
};

class IOfflineSubtitleFinalizer {
public:
    virtual ~IOfflineSubtitleFinalizer() = default;
    virtual bool accepts(const FinalizeContext &) const = 0;
    virtual Status run(const FinalizeContext &, SubtitleDocument &doc, const std::atomic<bool> &cancel) = 0;
};

class NullOfflineSubtitleFinalizer final : public IOfflineSubtitleFinalizer {
public:
    bool accepts(const FinalizeContext &) const override { return false; }
    Status run(const FinalizeContext &, SubtitleDocument &, const std::atomic<bool> &) override
    {
        return Status::error(ErrorCode::NotSupported);
    }
};

using IOfflineFinalizer = IOfflineSubtitleFinalizer;

} // namespace subtitle
