#pragma once
// 独立音频归档。会话线程 begin/finish，worker 在识别丢旧前 append，写失败不影响识别。

#include "subtitle/subtitle_error.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>

namespace subtitle {

class IAudioArchiveSink {
public:
    virtual ~IAudioArchiveSink() = default;
    virtual bool enabled() const noexcept = 0;
    virtual Status begin(const std::filesystem::path &mp4) = 0;
    virtual Status append(const float *pcm16k, size_t n, int64_t first16k) = 0;
    virtual void markBoundary(int64_t at16k) noexcept = 0;
    virtual Status finish(bool keepFile) = 0;
    virtual std::filesystem::path path() const = 0;
    virtual Status lastError() const = 0;
};

class NullAudioArchiveSink final : public IAudioArchiveSink {
public:
    bool enabled() const noexcept override { return false; }
    Status begin(const std::filesystem::path &) override { return Status::success(); }
    Status append(const float *, size_t, int64_t) override { return Status::success(); }
    void markBoundary(int64_t) noexcept override {}
    Status finish(bool) override { return Status::success(); }
    std::filesystem::path path() const override { return {}; }
    Status lastError() const override { return Status::success(); }
};

} // namespace subtitle
