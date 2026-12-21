#pragma once

#include "subtitle/runtime/asr_backend.h"
#include "subtitle/subtitle_clock.h"

#include <atomic>
#include <chrono>
#include <future>
#include <stdexcept>
#include <thread>
#include <utility>

namespace subtitle {

class FakeAsrBackend final : public IAsrBackend {
public:
    struct Feed { int64_t first16k; size_t count; };
    struct Boundary { int64_t at16k; size_t accepted; };

    EngineRequest request;
    Status openStatus, acceptStatus, boundaryStatus, pollStatus, flushStatus;
    std::string text = "final";
    ManualClock *clock = nullptr;
    double rtf = 0;
    std::chrono::milliseconds delay{0};
    std::atomic<bool> hold{false}, cancelled{false};
    std::atomic<int> accepts{0};
    bool throwOnAccept = false, holdClose = false, contiguous = true, finalOnAccept = false;
    std::promise<void> closeStarted, resumeClose;
    int opens = 0, closes = 0, polls = 0, flushes = 0;
    std::vector<Feed> feeds;
    std::vector<Boundary> boundaries;
    std::vector<float> pcm;
    std::thread::id workerThread;
    bool serialized = true;

    ~FakeAsrBackend() override { close(); }

    Status open(const EngineRequest &config, AsrBackendInfo *info) override
    {
        ++opens;
        workerThread = std::this_thread::get_id();
        request = config;
        if (info) *info = {"fake", "cpu", "test", 1};
        m_open = true;
        return openStatus;
    }

    Status accept(const float *samples, size_t count, int64_t first16k) override
    {
        checkThread();
        ++accepts;
        const auto resume = std::chrono::steady_clock::now() + delay;
        while (!cancelled && (hold || std::chrono::steady_clock::now() < resume))
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (cancelled) return Status::error(ErrorCode::Cancelled);
        if (throwOnAccept) throw std::runtime_error("accept");
        if (!acceptStatus.ok()) return acceptStatus;
        if (first16k != m_end16k || !count) {
            contiguous = false;
            return Status::error(ErrorCode::InvalidArgument);
        }
        if (clock) clock->advance(int64_t(rtf * double(count) / kAsrSamplesPerMs));
        feeds.push_back({first16k, count});
        pcm.insert(pcm.end(), samples, samples + count);
        m_end16k += int64_t(count);
        if (finalOnAccept && !request.stream && m_end16k > m_begin16k) {
            m_ready.push_back(result());
            m_begin16k = m_end16k;
        }
        if (request.stream) {
            auto draft = result();
            draft.kind = AsrResultKind::Stream;
            draft.utt = int64_t(boundaries.size() + 1);
            m_ready.push_back(std::move(draft));
        }
        return Status::success();
    }

    Status markBoundary(int64_t at16k) override
    {
        checkThread();
        boundaries.push_back({at16k, pcm.size()});
        if (!boundaryStatus.ok()) return boundaryStatus;
        if (m_end16k > m_begin16k) {
            auto final = result();
            final.forcedCut = true;
            m_ready.push_back(std::move(final));
        }
        m_begin16k = m_end16k = at16k;
        return Status::success();
    }

    Status poll(std::vector<AsrResult> &out) override
    {
        checkThread();
        ++polls;
        if (!pollStatus.ok()) return pollStatus;
        for (auto &event : m_ready) out.push_back(std::move(event));
        m_ready.clear();
        return Status::success();
    }

    Status flush(std::vector<AsrResult> &out) override
    {
        checkThread();
        ++flushes;
        if (!flushStatus.ok()) return flushStatus;
        if (m_end16k > m_begin16k) out.push_back(result());
        return Status::success();
    }

    void requestCancel() noexcept override { cancelled = true; }
    void close() noexcept override
    {
        if (!m_open) return;
        checkThread();
        if (holdClose) {
            closeStarted.set_value();
            serialized &= resumeClose.get_future().wait_for(std::chrono::seconds(5)) == std::future_status::ready;
        }
        m_open = false;
        ++closes;
    }

private:
    void checkThread() noexcept { serialized &= m_open && workerThread == std::this_thread::get_id(); }
    AsrResult result() const
    {
        AsrResult event;
        event.begin16k = m_begin16k;
        event.end16k = m_end16k;
        event.text = text;
        return event;
    }

    bool m_open = false;
    int64_t m_begin16k = 0, m_end16k = 0;
    std::vector<AsrResult> m_ready;
};

} // namespace subtitle
