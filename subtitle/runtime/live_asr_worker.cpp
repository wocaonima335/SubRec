#include "subtitle/runtime/live_asr_worker.h"

#include "subtitle/audio/mono_resampler_16k.h"
#include "subtitle/runtime/audio_archive_sink.h"
#include "subtitle/runtime/timeline_mapper.h"
#include "subtitle/tap/audio_tap.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <limits>
#include <mutex>
#include <thread>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace subtitle {

int64_t dropTapOnPressure(AudioTap &tap, int percent, int64_t keepSamples) noexcept;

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
    bool m_started = false, m_done = false;
    LiveAsrStats m_snapshot;

    struct Chunk {
        int64_t first16k;
        std::vector<float> pcm;
    };
    std::deque<Chunk> m_queue;
    size_t m_offset = 0, m_nextBoundary = 0;
    int64_t m_queued16k = 0, m_expected48k = 0;
    MonoResampler16k m_resampler;
    std::vector<float> m_output;
    static constexpr std::array<float, 4096> silence{};
    LiveAsrStats m_stats;
    bool m_failed = false;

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
        if (m_failed || m_stop) return;
        if (check(callSafely([&] { return m_deps.backend->markBoundary(at16k); }))) collect(false);
    }

    int64_t first16k() const
    {
        return m_queue.empty() ? m_stats.received16k : m_queue.front().first16k + int64_t(m_offset);
    }

    void consume(int64_t count)
    {
        m_queued16k -= count;
        while (count > 0) {
            const size_t available = m_queue.front().pcm.size() - m_offset;
            if (count < int64_t(available)) {
                m_offset += size_t(count);
                return;
            }
            count -= int64_t(available);
            m_queue.pop_front();
            m_offset = 0;
        }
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
        m_deps.timeline->onSplice(tap48k);
        m_deps.archive->markBoundary(m_deps.timeline->toOutput16k(tap48k));
        ++m_stats.splices;
    }

    void emergencyDrop()
    {
        const auto &lag = m_deps.lag;
        const int64_t dropped = dropTapOnPressure(*m_deps.tap, lag.tapEmergencyPercent, int64_t(lag.keepMs) * 48);
        if (!dropped) return;
        ++m_stats.tapEmergencyDrops;
        flushResampler(false);
        const int64_t begin = m_stats.received16k;
        m_expected48k += dropped;
        const int64_t end = tapToAsrSamples(m_expected48k);
        while (!m_stop && m_stats.received16k < end)
            append(silence.data(), size_t(std::min<int64_t>(end - m_stats.received16k, silence.size())), false);
        m_resampler.reset();
        m_output.clear();
        m_resampler.process(silence.data(), size_t(m_expected48k % 3), m_output);
        if (!m_stop && end > begin) m_deps.sink->onDropped({begin, end});
    }

    void ingest(const AudioTap::Block &block)
    {
        struct Release {
            AudioTap &tap;
            ~Release() { tap.release(); }
        } release{*m_deps.tap};
        ++m_stats.blocks;
        if (block.pts48k > std::numeric_limits<int64_t>::max() - block.samples) {
            check(Status::error(ErrorCode::InvalidArgument, "audio pts overflow"));
            return;
        }
        if (block.pts48k > m_expected48k) {
            m_stats.gapSamples += uint64_t(block.pts48k - m_expected48k);
            while (!m_stop && block.pts48k > m_expected48k) {
                const auto count = std::min<int64_t>(block.pts48k - m_expected48k, silence.size());
                resample(silence.data(), size_t(count));
            }
        }
        if (m_stop) return;
        if (block.splice) splice(block.pts48k);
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

    void prepareFeed()
    {
        const auto &lag = m_deps.lag;
        const bool overloaded = m_queued16k > int64_t(lag.maxLagMs) * kAsrSamplesPerMs;
        if (overloaded) {
            const int64_t begin = first16k();
            const int64_t dropped = m_queued16k - int64_t(lag.keepMs) * kAsrSamplesPerMs;
            consume(dropped);
            ++m_stats.lagDropEvents;
            m_stats.lagDroppedSamples16k += uint64_t(dropped);
            m_deps.sink->onDropped({begin, first16k()});
        }
        publish();
        const auto &boundaries = m_deps.timeline->boundaries16k();
        while (!m_stop && m_nextBoundary < boundaries.size() && boundaries[m_nextBoundary] <= first16k()) {
            const int64_t at16k = boundaries[m_nextBoundary++];
            m_deps.sink->onBoundary(at16k);
            markBoundary(at16k);
        }
        if (overloaded && (!m_nextBoundary || boundaries[m_nextBoundary - 1] != first16k()))
            markBoundary(first16k());
    }

    void feed()
    {
        const auto &pcm = m_queue.front().pcm;
        size_t count = pcm.size() - m_offset;
        const auto &boundaries = m_deps.timeline->boundaries16k();
        if (m_nextBoundary < boundaries.size())
            count = std::min(count, size_t(boundaries[m_nextBoundary] - first16k()));
        const int64_t before = m_deps.clock->nowMs();
        if (!check(callSafely([&] { return m_deps.backend->accept(pcm.data() + m_offset, count, first16k()); }))) return;
        const double rtf = double(m_deps.clock->nowMs() - before) * kAsrSamplesPerMs / double(count);
        m_stats.rtfEwma = m_stats.fed16k ? 0.8 * m_stats.rtfEwma + 0.2 * rtf : rtf;
        m_stats.fed16k += int64_t(count);
        consume(int64_t(count));
        collect(false);
    }

    void idle()
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_wake.wait_for(lock, std::chrono::milliseconds(m_deps.lag.idleSleepMs), [this] { return m_stop.load(); });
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
            prepareFeed();
            if (m_stop) return;
            if (!m_queue.empty()) {
                feed();
            } else if (eof) {
                if (!m_failed) collect(true);
                if (!m_failed && !m_stop) m_deps.sink->onFinished(m_stats.received16k);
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
            check(Status::error(ErrorCode::OutOfMemory));
        } catch (...) {
            check(Status::error(ErrorCode::InternalError));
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
    if (state.m_started) return Status::error(ErrorCode::NotReady);
    if (!deps.tap || !deps.backend || !deps.sink || lag.keepMs < 0 || lag.maxLagMs < lag.keepMs ||
        lag.feedChunkMs <= 0 || lag.idleSleepMs < 0 || lag.tapEmergencyPercent < 0 || lag.tapEmergencyPercent > 100)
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
    if (!state.m_thread.joinable()) return;
    {
        std::lock_guard<std::mutex> lock(state.m_mutex);
        if (state.m_done || state.m_stop.exchange(true)) return;
    }
    state.m_wake.notify_all();
    state.m_deps.backend->requestCancel();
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
    return m_impl->m_snapshot;
}

} // namespace subtitle
