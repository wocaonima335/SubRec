#include "subtitle/runtime/live_asr_worker.h"

#include "subtitle/audio/mono_resampler_16k.h"
#include "subtitle/core/diagnostic_log.h"
#include "subtitle/runtime/audio_archive_sink.h"
#include "subtitle/runtime/timeline_mapper.h"
#include "subtitle/tap/audio_tap.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <limits>
#include <mutex>
#include <thread>
#include <string>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace subtitle {

namespace {
template<class Operation>
Status callSafely(Operation operation) noexcept
{
    try {
        return operation();
    } catch (const std::bad_alloc &) {
        return Status::error(ErrorCode::OutOfMemory);
    } catch (...) {
        return Status::error(ErrorCode::InternalError);
    }
}
} // namespace

struct LiveAsrWorker::Impl {
    explicit Impl(Deps deps) : m_deps(std::move(deps))
    {
        if (!m_deps.archive) m_deps.archive = &m_nullArchive;
        if (!m_deps.timeline) m_deps.timeline = &m_timeline;
        if (!m_deps.clock) m_deps.clock = &m_clock;
    }

    Deps m_deps;
    NullAudioArchiveSink m_nullArchive;
    PauseTimelineMapper m_timeline;
    SteadyClock m_clock;
    std::thread m_thread;
    std::atomic<bool> m_stop{false};
    std::mutex m_mutex;
    std::condition_variable m_wake;
    bool m_started = false, m_closing = false, m_done = false;
    LiveAsrStats m_snapshot;

    struct Chunk {
        int64_t first16k;
        std::vector<float> pcm;
    };
    std::deque<Chunk> m_queue;
    std::deque<int64_t> m_pendingBoundaries;
    size_t m_offset = 0;
    int64_t m_queued16k = 0, m_expected48k = 0;
    int64_t m_lastFedEnd16k = 0, m_lastBoundary16k = -1;
    bool m_ignoreDropSplice = false;
    MonoResampler16k m_resampler;
    std::vector<float> m_output;
    static constexpr std::array<float, 4096> silence{};
    LiveAsrStats m_stats;
    bool m_failed = false, m_finished = false;

    void publish()
    {
        m_stats.lagSec = double(m_queued16k) / kAsrSampleRate;
        std::lock_guard<std::mutex> lock(m_mutex);
        m_snapshot = m_stats;
    }

    bool check(Status status)
    {
        if (m_stop || m_failed) return false;
        if (status.ok()) return true;
        m_failed = true;
        m_queue.clear();
        m_queued16k = 0;
        publish();
        m_deps.sink->onFailed(std::move(status));
        return false;
    }

    void collect(bool flush)
    {
        std::vector<AsrResult> results;
        auto status = callSafely([&] { return flush ? m_deps.backend->flush(results) : m_deps.backend->poll(results); });
        if (check(std::move(status)) && !results.empty()) m_deps.sink->onResults(std::move(results));
    }

    void markBoundary(int64_t at16k)
    {
        if (m_stop || m_lastBoundary16k == at16k) return;
        m_deps.sink->onBoundary(at16k);
        if (m_failed || m_stop) return;
        if (!check(callSafely([&] { return m_deps.backend->markBoundary(at16k); }))) return;
        m_lastBoundary16k = at16k;
        collect(false);
    }

    void deliverBoundaries(int64_t through16k)
    {
        while (!m_stop && !m_pendingBoundaries.empty() && m_pendingBoundaries.front() <= through16k) {
            const auto at16k = m_pendingBoundaries.front();
            m_pendingBoundaries.pop_front();
            markBoundary(at16k);
        }
    }

    int64_t first16k() const
    {
        return m_queue.empty() ? m_stats.received16k : m_queue.front().first16k + int64_t(m_offset);
    }

    int64_t consumeContiguous(int64_t count)
    {
        int64_t end = first16k();
        while (count > 0 && first16k() == end) {
            const auto size = m_queue.front().pcm.size();
            const auto take = std::min(count, int64_t(size - m_offset));
            m_queued16k -= take;
            count -= take;
            end += take;
            m_offset += size_t(take);
            if (m_offset == size) {
                m_queue.pop_front();
                m_offset = 0;
            }
        }
        return end;
    }

    void append(const float *pcm, size_t count, bool recognize = true)
    {
        if (!count) return;
        if (m_deps.archive->enabled())
            callSafely([&] { return m_deps.archive->append(pcm, count, m_stats.received16k); });
        if (recognize && !m_failed) {
            const size_t limit = size_t(m_deps.lag.feedChunkMs) * kAsrSamplesPerMs;
            size_t used = 0;
            while (used < count) {
                const int64_t first = m_stats.received16k + int64_t(used);
                if (m_queue.empty() || m_queue.back().pcm.size() == limit ||
                    m_queue.back().first16k + int64_t(m_queue.back().pcm.size()) != first)
                    m_queue.push_back({first, {}});
                auto &samples = m_queue.back().pcm;
                const size_t take = std::min(count - used, limit - samples.size());
                samples.insert(samples.end(), pcm + used, pcm + used + take);
                used += take;
            }
            m_queued16k += int64_t(count);
        }
        m_stats.received16k += int64_t(count);
    }

    void resample(const float *pcm, size_t count)
    {
        m_output.clear();
        m_resampler.process(pcm, count, m_output);
        append(m_output.data(), m_output.size());
        m_expected48k += int64_t(count);
    }

    void flushResampler(bool eof)
    {
        m_output.clear();
        m_resampler.flush(m_output);
        if (!eof && m_expected48k % 3 != 0) {
            if (!m_output.empty()) m_output.pop_back();
            m_resampler.process(silence.data(), size_t(m_expected48k % 3), m_output);
        }
        append(m_output.data(), m_output.size());
    }

    void splice(int64_t tap48k)
    {
        flushResampler(false);
        const auto &boundaries = m_deps.timeline->boundaries16k();
        const auto previous = boundaries.size();
        m_deps.timeline->onSplice(tap48k);
        if (boundaries.size() > previous) m_pendingBoundaries.push_back(boundaries.back());
        m_deps.archive->markBoundary(m_deps.timeline->toOutput16k(tap48k));
        ++m_stats.splices;
    }

    void reportDrop(DroppedRange range)
    {
        if (range.archived) {
            ++m_stats.lagDropEvents;
            m_stats.lagDroppedSamples16k += uint64_t(range.end16k - range.begin16k);
        } else {
            ++m_stats.tapEmergencyDrops;
        }
        m_deps.sink->onDropped(range);
    }

    void skipSilence(int64_t samples48k, bool archived)
    {
        const int64_t begin = tapToAsrSamples(m_expected48k);
        const int64_t end = tapToAsrSamples(m_expected48k + samples48k);
        constexpr int64_t delay = MonoResampler16k::groupDelay48k();
        const bool keepFilter = archived && int64_t(m_deps.lag.maxLagMs) * 48 >= delay;
        if (keepFilter) samples48k = end * 3 + delay - m_expected48k;
        m_output.clear();
        if (archived) {
            const auto pureSilence16k = std::max<int64_t>(0, (samples48k - 2 * delay) / 3);
            const auto filterWindow = size_t(samples48k - 3 * pureSilence16k);
            m_resampler.process(silence.data(), filterWindow, m_output);
        }
        if (!keepFilter) m_resampler.flush(m_output);
        m_expected48k += samples48k;
        const size_t pending = std::min(m_output.size(), size_t(begin - m_stats.received16k));
        append(m_output.data(), pending);
        if (archived && pending < m_output.size())
            append(m_output.data() + pending, std::min(m_output.size() - pending, size_t(end - begin)), false);
        while (!m_stop && m_stats.received16k < end && m_deps.archive->enabled())
            append(silence.data(), size_t(std::min<int64_t>(end - m_stats.received16k, silence.size())), false);
        if (m_stop) return;
        m_stats.received16k = end;
        if (!keepFilter) {
            m_output.clear();
            m_resampler.process(silence.data(), size_t(m_expected48k % 3), m_output);
        }
        if (!m_failed && (end > begin || !archived)) {
            m_pendingBoundaries.push_back(end);
            reportDrop({begin, end, archived});
        }
    }

    void emergencyDrop()
    {
        const auto &lag = m_deps.lag;
        const int64_t capacity48k = int64_t(m_deps.tapCapacityMs) * 48;
        if (!lag.tapEmergencyPercent || m_deps.tap->backlogSamples() * 100 <= capacity48k * lag.tapEmergencyPercent)
            return;
        const int64_t dropped = m_deps.tap->dropOldest(int64_t(lag.keepMs) * 48);
        if (!dropped) return;
        m_ignoreDropSplice = true;
        if (dropped > std::numeric_limits<int64_t>::max() - m_expected48k) {
            check(Status::error(ErrorCode::InvalidArgument, "audio pts overflow"));
            return;
        }
        skipSilence(dropped, false);
    }

    void ingest(const AudioTap::Block &block)
    {
        struct Release {
            AudioTap &tap;
            ~Release() { tap.release(); }
        } release{*m_deps.tap};
        ++m_stats.blocks;
        const bool dropSplice = std::exchange(m_ignoreDropSplice, false);
        if (block.pts48k > std::numeric_limits<int64_t>::max() - block.samples) {
            check(Status::error(ErrorCode::InvalidArgument, "audio pts overflow"));
            return;
        }
        if (block.pts48k > m_expected48k) {
            const int64_t gap = block.pts48k - m_expected48k;
            m_stats.gapSamples += uint64_t(gap);
            const int64_t limit = int64_t(m_deps.lag.maxLagMs) * 48;
            if (gap > limit) skipSilence(gap - limit, true);
            while (!m_stop && block.pts48k > m_expected48k) {
                const auto count = std::min<int64_t>(block.pts48k - m_expected48k, silence.size());
                resample(silence.data(), size_t(count));
            }
        }
        if (m_stop) return;
        if (block.splice && !dropSplice) splice(block.pts48k);
        const auto skip = std::min<uint64_t>(uint64_t(m_expected48k) - uint64_t(block.pts48k), block.samples);
        resample(block.mono + skip, size_t(block.samples - skip));
    }

    AudioTap::Pop drain()
    {
        auto &tap = *m_deps.tap;
        while (!m_stop) {
            AudioTap::Block block{};
            auto result = tap.pop(block);
            if ((result == AudioTap::Pop::Empty || result == AudioTap::Pop::Eof) && tap.spliceRequested()) {
                result = tap.pop(block);
                if (result == AudioTap::Pop::Empty || result == AudioTap::Pop::Eof) {
                    tap.consumeSpliceRequest();
                    splice(m_expected48k);
                }
            }
            if (result != AudioTap::Pop::Data) return result;
            ingest(block);
        }
        return AudioTap::Pop::Aborted;
    }

    void prepareFeed(bool eof)
    {
        const auto &lag = m_deps.lag;
        if (!eof && m_queued16k > int64_t(lag.maxLagMs) * kAsrSamplesPerMs) {
            int64_t remaining = m_queued16k - int64_t(lag.keepMs) * kAsrSamplesPerMs;
            while (remaining > 0 && !m_failed && !m_stop) {
                const int64_t begin = first16k();
                const int64_t end = consumeContiguous(remaining);
                remaining -= end - begin;
                reportDrop({begin, end});
                deliverBoundaries(end);
                markBoundary(end);
            }
        }
        publish();
        deliverBoundaries(first16k());
    }

    void feed()
    {
        const int64_t first = first16k();
        if (first != m_lastFedEnd16k && first != m_lastBoundary16k) markBoundary(first);
        if (m_failed || m_stop) return;
        const auto &pcm = m_queue.front().pcm;
        size_t count = pcm.size() - m_offset;
        if (!m_pendingBoundaries.empty())
            count = std::min(count, size_t(m_pendingBoundaries.front() - first));
        const auto acceptStarted = std::chrono::steady_clock::now();
        const int64_t before = m_deps.clock->nowMs();
        const auto status = callSafely([&] { return m_deps.backend->accept(pcm.data() + m_offset, count, first); });
        const auto acceptMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - acceptStarted).count();
        if (acceptMs > 200) {
            const auto line = std::string("[SubDiag:obs] slowAccept acceptMs=") + std::to_string(acceptMs) +
                " first16k=" + std::to_string(first) + " count=" + std::to_string(count);
            diagnostic::log(line.c_str());
        }
        if (!check(status)) return;
        const double rtf = double(m_deps.clock->nowMs() - before) * kAsrSamplesPerMs / double(count);
        m_stats.rtfEwma = m_stats.fed16k ? 0.8 * m_stats.rtfEwma + 0.2 * rtf : rtf;
        m_stats.fed16k += int64_t(count);
        m_lastFedEnd16k = consumeContiguous(int64_t(count));
        m_lastBoundary16k = -1;
        collect(false);
    }

    void idle()
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_wake.wait_for(lock, std::chrono::milliseconds(m_deps.lag.idleSleepMs), [this] { return m_stop.load(); });
    }

    void finish()
    {
        if (m_stop || m_finished) return;
        m_finished = true;
        m_deps.sink->onFinished(m_stats.received16k);
    }

    void drainAfterException(ErrorCode code) noexcept
    {
        try {
            check(Status::error(code));
        } catch (...) {}
        while (!m_stop) {
            AudioTap::Block block{};
            const auto result = m_deps.tap->pop(block);
            if (result == AudioTap::Pop::Aborted) return;
            if (result == AudioTap::Pop::Eof) {
                try {
                    flushResampler(true);
                    finish();
                } catch (...) {}
                return;
            }
            if (result == AudioTap::Pop::Empty) {
                idle();
                continue;
            }
            try {
                ingest(block);
            } catch (...) {}
        }
    }

    void process()
    {
        m_deps.timeline->reset();
        AsrBackendInfo info;
        if (m_stop) return;
        check(callSafely([&] { return m_deps.backend->open(m_deps.request, &info); }));
        bool eof = false;
        while (!m_stop) {
            if (!m_failed && !eof) emergencyDrop();
            const auto result = drain();
            if (result == AudioTap::Pop::Aborted || m_stop) return;
            if (!eof && result == AudioTap::Pop::Eof) {
                flushResampler(true);
                eof = true;
            }
            prepareFeed(eof);
            if (m_stop) return;
            if (!m_queue.empty()) {
                feed();
            } else if (eof) {
                if (!m_failed) collect(true);
                finish();
                return;
            } else {
                idle();
            }
        }
    }

    void run() noexcept
    {
#ifdef _WIN32
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
        try {
            process();
        } catch (const std::bad_alloc &) {
            drainAfterException(ErrorCode::OutOfMemory);
        } catch (...) {
            drainAfterException(ErrorCode::InternalError);
        }
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_closing = true;
        }
        m_deps.backend->close();
        publish();
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_done = true;
        }
        m_wake.notify_all();
    }
};

LiveAsrWorker::LiveAsrWorker(Deps deps) : m_impl(std::make_unique<Impl>(std::move(deps))) {}

LiveAsrWorker::~LiveAsrWorker()
{
    if (m_impl->m_thread.joinable()) {
        requestStop();
        m_impl->m_thread.join();
    }
}

Status LiveAsrWorker::start()
{
    auto &state = *m_impl;
    const auto &deps = state.m_deps;
    const auto &lag = deps.lag;
    std::lock_guard<std::mutex> lock(state.m_mutex);
    if (state.m_started) return Status::error(ErrorCode::NotReady);
    if (!deps.tap || !deps.backend || !deps.sink || deps.tapCapacityMs <= 0 || lag.keepMs < 0 ||
        lag.maxLagMs < lag.keepMs || lag.feedChunkMs <= 0 || lag.idleSleepMs < 1 ||
        lag.tapEmergencyPercent < 0 || lag.tapEmergencyPercent > 100)
        return Status::error(ErrorCode::InvalidArgument);
    try {
        state.m_thread = std::thread(&Impl::run, &state);
        state.m_started = true;
        return Status::success();
    } catch (const std::bad_alloc &) {
        return Status::error(ErrorCode::OutOfMemory);
    } catch (...) {
        return Status::error(ErrorCode::InternalError);
    }
}

void LiveAsrWorker::requestStop() noexcept
{
    auto &state = *m_impl;
    {
        std::lock_guard<std::mutex> lock(state.m_mutex);
        if (!state.m_started || state.m_done || state.m_closing || state.m_stop.exchange(true)) return;
        state.m_deps.backend->requestCancel();
    }
    state.m_wake.notify_all();
}

bool LiveAsrWorker::join(std::chrono::milliseconds timeout)
{
    auto &state = *m_impl;
    if (!state.m_thread.joinable()) return true;
    std::unique_lock<std::mutex> lock(state.m_mutex);
    if (!state.m_wake.wait_for(lock, timeout, [&state] { return state.m_done; })) return false;
    lock.unlock();
    state.m_thread.join();
    return true;
}

LiveAsrStats LiveAsrWorker::stats() const
{
    std::lock_guard<std::mutex> lock(m_impl->m_mutex);
    auto snapshot = m_impl->m_snapshot;
    if (m_impl->m_deps.tap)
        snapshot.lagSec += double(tapToAsrSamples(m_impl->m_deps.tap->backlogSamples())) / kAsrSampleRate;
    return snapshot;
}

} // namespace subtitle
