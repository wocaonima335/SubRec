#include "fake_asr_backend.h"
#include "../subtitle_tap/test_support.h"
#include "subtitle/audio/mono_resampler_16k.h"
#include "subtitle/runtime/audio_archive_sink.h"
#include "subtitle/runtime/live_asr_worker.h"
#include "subtitle/runtime/offline_finalizer.h"
#include "subtitle/runtime/timeline_mapper.h"
#include "subtitle/tap/audio_tap.h"

#include <algorithm>
#include <iterator>

using namespace subtitle;
using namespace std::chrono_literals;

namespace {
void timeline_pause_boundaries_monotonic()
{
    TimelineMapper timeline;
    CHECK(timeline.toOutput16k(48002) == 16000 && timeline.toOutputMs(48047) == 1000);
    for (int64_t pts : {0, 480, 482, 480, 240, 960}) timeline.onSplice(pts);
    CHECK(timeline.boundaries16k() == std::vector<int64_t>({0, 160, 320}));
    CHECK(timeline.toOutput16k(48000) == 16000 && timeline.toOutputMs(48000) == 1000);
    timeline.reset();
    CHECK(timeline.boundaries16k().empty() && timeline.toOutput16k(3) == 1);
    NullAudioArchiveSink archive;
    CHECK(!archive.enabled() && archive.path().empty() && archive.begin({}).ok());
    CHECK(archive.append(nullptr, 0, 0).ok() && archive.finish(false).ok() && archive.lastError().ok());
    CHECK(!NullOfflineSubtitleFinalizer{}.accepts({}));
    DefaultAsrBackendFactory factory("asr");
    Status error;
    CHECK(!factory.create(AsrExecutor::ChildProcess, &error) && error.code == ErrorCode::NotSupported);
    CHECK(!BackendConfig{}.stream && BackendEvent{}.kind == AsrResultKind::Final);
}

#if SUBREC_TAP_HAS_FFMPEG
struct Archive final : IAudioArchiveSink {
    std::vector<float> pcm;
    std::vector<int64_t> boundaries;
    bool continuous = true;
    Status error;

    bool enabled() const noexcept override { return true; }
    Status begin(const std::filesystem::path &) override { return {}; }
    Status append(const float *samples, size_t count, int64_t first16k) override
    {
        continuous &= first16k == int64_t(pcm.size());
        pcm.insert(pcm.end(), samples, samples + count);
        return error;
    }
    void markBoundary(int64_t at16k) noexcept override { boundaries.push_back(at16k); }
    Status finish(bool) override { return {}; }
    std::filesystem::path path() const override { return {}; }
    Status lastError() const override { return error; }
};

struct Session final : IAsrResultSink {
    explicit Session(int capacityMs = 1000)
        : tap(std::make_shared<AudioTap>(capacityMs)), deps{tap, &backend, &archive, &timeline, this, &clock, {}, {}, capacityMs}
    {
        deps.lag.idleSleepMs = 1;
    }

    std::shared_ptr<AudioTap> tap;
    FakeAsrBackend backend;
    Archive archive;
    PauseTimelineMapper timeline;
    ManualClock clock;
    LiveAsrWorker::Deps deps;
    std::vector<AsrResult> results;
    std::vector<DroppedRange> dropped;
    std::vector<size_t> archivedAtDrop;
    std::vector<int64_t> boundaries, finished;
    std::vector<Status> failures;
    std::atomic<int> failureCount{0}, resultCount{0};
    bool callbacksOnWorker = true;
    bool throwOnResults = false, throwOnFailed = false;
    size_t resultsAtFinish = 0;
    std::unique_ptr<LiveAsrWorker> worker;

    void checkThread() { callbacksOnWorker &= std::this_thread::get_id() == backend.workerThread; }
    void onResults(std::vector<AsrResult> events) override
    {
        checkThread();
        if (throwOnResults) throw std::runtime_error("onResults");
        std::move(events.begin(), events.end(), std::back_inserter(results));
        resultCount = int(results.size());
    }
    void onBoundary(int64_t at16k) override
    {
        checkThread();
        boundaries.push_back(at16k);
    }
    void onDropped(DroppedRange range) override
    {
        checkThread();
        dropped.push_back(range);
        archivedAtDrop.push_back(archive.pcm.size());
    }
    void onFailed(Status error) override
    {
        checkThread();
        failures.push_back(std::move(error));
        ++failureCount;
        if (throwOnFailed) throw std::runtime_error("onFailed");
    }
    void onFinished(int64_t total16k) override
    {
        checkThread();
        resultsAtFinish = results.size();
        finished.push_back(total16k);
    }

    void push(int64_t pts48k, int count, float value = 0.5f)
    {
        Frame frame(count);
        frame.av.pts = pts48k;
        std::fill(frame.first.begin(), frame.first.end(), value);
        tap->push(frame.av);
        CHECK(tap->stats().droppedBlocks == 0);
    }

    void start()
    {
        worker = std::make_unique<LiveAsrWorker>(deps);
        CHECK(worker->join(0ms) && worker->start().ok());
    }
    LiveAsrStats join()
    {
        CHECK(worker->join(5s) && worker->join(0ms));
        CHECK(backend.opens == 1 && backend.closes == 1 && backend.serialized);
        CHECK(backend.workerThread != std::this_thread::get_id() && callbacksOnWorker);
        return worker->stats();
    }
    LiveAsrStats complete()
    {
        tap->finish();
        if (!worker) start();
        const auto stats = join();
        CHECK(failures.empty() && backend.flushes == 1);
        CHECK(finished == std::vector<int64_t>{stats.received16k});
        CHECK(stats.lagSec == 0 && tap->backlogSamples() == 0);
        return stats;
    }
};

std::vector<float> resampled(const std::vector<float> &input)
{
    MonoResampler16k resampler;
    std::vector<float> output;
    resampler.process(input.data(), input.size(), output);
    resampler.flush(output);
    return output;
}

void worker_feeds_contiguous_16k()
{
    Session session;
    CHECK(session.deps.lag.maxLagMs == 8000 && session.deps.lag.keepMs == 2000);
    CHECK(session.deps.lag.feedChunkMs == 200 && session.deps.lag.tapEmergencyPercent == 80);
    session.deps.lag.feedChunkMs = 10;
    session.backend.clock = &session.clock;
    session.backend.rtf = 0.5;
    session.deps.archive = nullptr;
    session.deps.timeline = nullptr;
    std::vector<float> input;
    for (int count : {17, 1007, 7, 1024, 2048, 697}) {
        const float value = float(input.size()) / 4800;
        session.push(int64_t(input.size()), count, value);
        input.insert(input.end(), count, value);
    }
    const auto stats = session.complete();
    CHECK(stats.blocks == 6 && stats.gapSamples == 0 && stats.fed16k == 1600 && stats.received16k == 1600);
    CHECK(session.backend.pcm == resampled(input) && session.backend.feeds.size() == 10);
    int64_t next = 0;
    for (auto feed : session.backend.feeds) {
        CHECK(feed.first16k == next && feed.count == 160);
        next += int64_t(feed.count);
    }
    CHECK(!session.backend.request.stream && session.backend.polls == 10);
    CHECK(stats.rtfEwma == 0.5 && session.results.size() == 1 && session.results.front().kind == AsrResultKind::Final);
}

void worker_gap_fill_zero()
{
    Session session;
    session.push(480, 480);
    session.push(1920, 480);
    session.push(2160, 480, -0.5f);
    const auto stats = session.complete();
    CHECK(stats.gapSamples == 1440 && stats.fed16k == 880);
    std::vector<float> input(2640);
    std::fill(input.begin() + 480, input.begin() + 960, 0.5f);
    std::fill(input.begin() + 1920, input.begin() + 2400, 0.5f);
    std::fill(input.begin() + 2400, input.end(), -0.5f);
    CHECK(session.backend.pcm == resampled(input) && session.archive.pcm == session.backend.pcm);
    CHECK(session.backend.pcm[100] == 0 && session.backend.pcm[500] == 0);
}

void worker_large_gap_limits_queued_silence()
{
    for (int gap : {4803, 10 * kTapSampleRate}) {
        Session session;
        session.deps.lag = {100, 20, 10, 1, 0};
        session.push(0, 481);
        session.push(481 + gap, 479);
        const auto stats = session.complete();
        const int64_t end = 160 + gap / 3 - 1600;
        CHECK(stats.gapSamples == uint64_t(gap) && stats.received16k == gap / 3 + 320);
        CHECK(stats.lagDropEvents == 1 && stats.lagDroppedSamples16k == uint64_t(end - 160) && stats.fed16k == 1920);
        CHECK(session.dropped.size() == 1 && session.dropped[0].archived);
        CHECK(session.dropped[0].begin16k == 160 && session.dropped[0].end16k == end);
        CHECK(session.boundaries == std::vector<int64_t>{end} && session.timeline.boundaries16k().empty());
        CHECK(session.backend.contiguous && session.backend.boundaries.size() == 1);
        CHECK(session.backend.boundaries.front().at16k == end && session.backend.boundaries.front().accepted == 160);
        std::vector<float> input(481, 0.5f);
        input.insert(input.end(), gap, 0.f);
        input.insert(input.end(), 479, 0.5f);
        CHECK(session.archive.continuous && session.archive.pcm == resampled(input));
        CHECK(session.archivedAtDrop == std::vector<size_t>{size_t(end)});
    }
}

void worker_lag_drop_oldest_marks_boundary()
{
    constexpr int delay = MonoResampler16k::groupDelay48k();
    for (int duration : {100, 200}) {
        Session session;
        session.deps.lag = {100, 30, 20, 1, 80};
        session.push(0, duration * 48 + delay);
        session.start();
        eventually([&] { return session.backend.accepts > 0; });
        const auto stats = session.complete();
        CHECK(stats.splices == 0 && session.timeline.boundaries16k().empty());
        if (duration == 100) {
            CHECK(stats.lagDropEvents == 0 && session.backend.boundaries.empty() && stats.fed16k == 1600 + delay / 3);
            continue;
        }
        CHECK(stats.lagDropEvents == 1 && stats.lagDroppedSamples16k == 2720 && stats.tapEmergencyDrops == 0);
        CHECK(stats.received16k == 3200 + delay / 3 && stats.fed16k == 480 + delay / 3);
        CHECK(session.dropped.size() == 1 && session.dropped[0].begin16k == 0 && session.dropped[0].end16k == 2720);
        CHECK(session.dropped[0].archived && session.boundaries == std::vector<int64_t>{2720});
        CHECK(session.backend.boundaries.size() == 1 && session.backend.boundaries[0].at16k == 2720);
        CHECK(session.backend.boundaries[0].accepted == 0 && session.backend.feeds.front().first16k == 2720);
    }

    Session live;
    live.deps.lag = {100, 30, 20, 1, 80};
    live.backend.hold = true;
    live.push(0, 480);
    live.start();
    eventually([&] { return live.backend.accepts == 1; });
    live.push(480, 9600);
    live.backend.hold = false;
    eventually([&] { return live.backend.accepts > 1; });
    const auto stats = live.complete();
    CHECK(stats.lagDropEvents == 1 && stats.received16k == stats.fed16k + int64_t(stats.lagDroppedSamples16k));
    CHECK(live.dropped.size() == 1 && live.dropped[0].begin16k == 150 && live.dropped[0].end16k == 2870);
    CHECK(live.boundaries == std::vector<int64_t>{2870} && live.timeline.boundaries16k().empty());
    CHECK(live.backend.boundaries.size() == 1 && live.backend.boundaries[0].accepted == 150);
    CHECK(live.results.size() == 2 && live.results[0].end16k == 150 && live.results[1].begin16k == 2870);
}

void worker_archive_receives_full_audio_before_drop()
{
    Session session;
    session.deps.lag = {40, 20, 10, 1, 80};
    session.push(0, 3840, -0.25f);
    session.push(3840, 960, 0.75f);
    session.start();
    eventually([&] { return session.backend.accepts > 0; });
    session.complete();
    std::vector<float> input(3840, -0.25f);
    input.insert(input.end(), 960, 0.75f);
    const auto expected = resampled(input);
    CHECK(session.archive.continuous && session.archive.pcm == expected);
    constexpr size_t tail = MonoResampler16k::groupDelay48k() / 3;
    CHECK(session.archivedAtDrop == std::vector<size_t>{expected.size() - tail});
    CHECK(session.backend.pcm == std::vector<float>(expected.end() - 320 - tail, expected.end()));

    Session diskFailure;
    diskFailure.archive.error = Status::error(ErrorCode::SpoolWriteFailed);
    diskFailure.push(0, 480);
    CHECK(diskFailure.complete().fed16k == 160 && !diskFailure.archive.lastError().ok());
}

void worker_splice_forwards_boundary()
{
    Session session;
    session.push(0, 481);
    session.tap->markSplice();
    session.push(481, 479);
    session.start();
    eventually([&] { return session.resultCount == 1; });
    session.tap->markSplice();
    eventually([&] { return session.resultCount == 2; });
    const auto stats = session.complete();
    CHECK(stats.splices == 2 && stats.fed16k == 320 && !session.tap->spliceRequested());
    CHECK(session.boundaries == std::vector<int64_t>({160, 320}));
    CHECK(session.timeline.boundaries16k() == session.boundaries && session.archive.boundaries == session.boundaries);
    CHECK(session.backend.boundaries.size() == 2 && session.results.size() == 2);
    for (size_t index = 0; index < 2; ++index) {
        CHECK(session.backend.boundaries[index].at16k == session.boundaries[index]);
        CHECK(session.backend.boundaries[index].accepted == size_t(session.boundaries[index]));
        CHECK(session.results[index].forcedCut && session.results[index].end16k == session.boundaries[index]);
    }
}

void worker_eof_flushes_backend()
{
    Session session;
    session.deps.request.stream.emplace().modelId = "streaming-paraformer-bilingual-zh-en-int8";
    session.backend.text = "末句";
    session.push(0, 17);
    const auto stats = session.complete();
    CHECK(stats.received16k == 6 && stats.fed16k == 6 && session.archive.pcm.size() == 6);
    CHECK(session.backend.request.stream->modelId == session.deps.request.stream->modelId);
    CHECK(session.resultsAtFinish == 2 && session.results.size() == 2);
    CHECK(session.results[0].kind == AsrResultKind::Stream && session.results[0].utt == 1);
    CHECK(session.results[1].kind == AsrResultKind::Final && session.results[1].text == "末句");
    CHECK(session.results[1].end16k == 6 && !session.results[1].forcedCut);
}

void worker_eof_keeps_queued_audio()
{
    Session session;
    session.deps.lag = {40, 0, 10, 1, 80};
    session.backend.hold = true;
    session.push(0, 480);
    session.start();
    eventually([&] { return session.backend.accepts == 1; });
    session.push(480, 9600);
    session.tap->finish();
    session.backend.hold = false;
    const auto stats = session.complete();
    CHECK(stats.lagDropEvents == 0 && stats.lagDroppedSamples16k == 0 && session.dropped.empty());
    CHECK(session.boundaries.empty() && session.backend.boundaries.empty());
    CHECK(stats.fed16k == 3360 && stats.received16k == stats.fed16k && session.backend.pcm == session.archive.pcm);
    CHECK(session.results.size() == 1 && session.results.front().end16k == 3360);
}

void worker_abort_skips_flush()
{
    for (bool stop : {false, true}) {
        Session session;
        session.backend.hold = true;
        session.push(0, 480);
        session.start();
        eventually([&] { return session.backend.accepts == 1; });
        CHECK(!session.worker->start().ok() && !session.worker->join(1ms));
        if (stop) session.worker->requestStop();
        else {
            session.tap->finish();
            session.tap->abort();
            session.backend.hold = false;
        }
        session.join();
        CHECK(session.backend.cancelled == stop && session.backend.flushes == 0);
        CHECK(session.finished.empty() && session.failures.empty() && session.archive.pcm.size() == 150);
    }
}

void worker_stop_during_close_no_cancel_after_close()
{
    Session session;
    session.backend.holdClose = true;
    auto closing = session.backend.closeStarted.get_future();
    session.tap->finish();
    session.start();
    CHECK(closing.wait_for(5s) == std::future_status::ready);
    std::thread stopper([&] { session.worker->requestStop(); });
    stopper.join();
    session.backend.resumeClose.set_value();
    session.join();
    session.worker->requestStop();
    CHECK(!session.backend.cancelled && session.finished == std::vector<int64_t>{0});
}

void worker_destructor_stops_running_thread()
{
    Session session;
    session.backend.hold = true;
    session.push(0, 480);
    session.start();
    eventually([&] { return session.backend.accepts == 1; });
    session.worker.reset();
    CHECK(session.backend.cancelled && session.backend.closes == 1 && session.backend.serialized);
    CHECK(session.backend.flushes == 0 && session.finished.empty() && session.failures.empty());
}

void worker_backend_failure_reports_once_and_keeps_draining()
{
    for (auto failure : {&FakeAsrBackend::openStatus, &FakeAsrBackend::acceptStatus, &FakeAsrBackend::pollStatus,
                         &FakeAsrBackend::boundaryStatus, &FakeAsrBackend::flushStatus}) {
        Session session;
        const bool failOpen = failure == &FakeAsrBackend::openStatus;
        const bool failFlush = failure == &FakeAsrBackend::flushStatus;
        const auto code = failOpen ? ErrorCode::EngineLoadFailed : ErrorCode::EngineRecognizeFailed;
        session.backend.*failure = Status::error(code);
        session.push(0, 480);
        if (failure == &FakeAsrBackend::boundaryStatus) session.tap->markSplice();
        session.start();
        if (!failFlush) eventually([&] { return session.failureCount == 1; });
        for (int index = 1; index < 20; ++index) session.push(index * 480, 480);
        session.tap->finish();
        const auto stats = session.join();
        CHECK(session.failures.size() == 1 && session.failures.front().code == code);
        CHECK(session.finished == std::vector<int64_t>{3200} && session.backend.flushes == int(failFlush));
        if (!failFlush) CHECK(session.backend.accepts == (failOpen ? 0 : 1));
        CHECK(stats.blocks == 20 && stats.received16k == 3200 && stats.fed16k == int64_t(session.backend.pcm.size()));
        CHECK(session.tap->backlogSamples() == 0 && session.archive.pcm.size() == 3200);
    }
}

void worker_backend_throws_reports_internal_error()
{
    Session session;
    session.backend.throwOnAccept = true;
    session.push(0, 480);
    session.start();
    eventually([&] { return session.failureCount == 1; });
    session.push(480, 480);
    session.tap->finish();
    const auto stats = session.join();
    CHECK(session.failures.size() == 1 && session.failures.front().code == ErrorCode::InternalError);
    CHECK(session.backend.accepts == 1 && session.backend.flushes == 0 && stats.fed16k == 0);
    CHECK(stats.blocks == 2 && stats.received16k == 320 && session.archive.pcm.size() == 320);
    CHECK(session.finished == std::vector<int64_t>{320} && session.tap->backlogSamples() == 0);
}

void worker_sink_throws_keeps_draining()
{
    Session session;
    session.deps.request.stream.emplace();
    session.throwOnResults = session.throwOnFailed = true;
    session.push(0, 480);
    session.start();
    eventually([&] { return session.failureCount == 1; });
    session.push(480, 480);
    session.tap->finish();
    const auto stats = session.join();
    CHECK(session.failures.size() == 1 && session.failures.front().code == ErrorCode::InternalError);
    CHECK(stats.blocks == 2 && session.tap->backlogSamples() == 0 && session.archive.pcm.size() == 320);
    CHECK(session.backend.flushes == 0 && session.finished == std::vector<int64_t>{320});
}

void worker_lag_policy_validation()
{
    Session session;
    CHECK(LiveAsrWorker::Deps{}.tapCapacityMs == 30000);
    for (int percent : {-1, 101}) {
        session.deps.lag.tapEmergencyPercent = percent;
        CHECK(LiveAsrWorker(session.deps).start().code == ErrorCode::InvalidArgument);
    }
    session.deps.lag.tapEmergencyPercent = 80;
    session.deps.lag.idleSleepMs = 0;
    CHECK(LiveAsrWorker(session.deps).start().code == ErrorCode::InvalidArgument);
    session.deps.lag.idleSleepMs = 1;
    session.deps.tapCapacityMs = 0;
    CHECK(LiveAsrWorker(session.deps).start().code == ErrorCode::InvalidArgument);
    for (int percent : {0, 100}) {
        Session full(100);
        full.deps.lag = {200, 0, 10, 1, percent};
        full.push(0, 4800);
        const auto stats = full.complete();
        CHECK(stats.tapEmergencyDrops == 0 && stats.fed16k == 1600 && full.dropped.empty());
    }
}

void worker_tap_emergency_drop()
{
    for (int blocks : {8, 9}) {
        Session session(100);
        session.deps.lag = {200, 20, 10, 1, 80};
        session.backend.hold = true;
        session.push(0, 480);
        session.start();
        eventually([&] { return session.backend.accepts == 1; });
        const auto lagBefore = session.worker->stats().lagSec;
        CHECK(lagBefore == 150.0 / kAsrSampleRate);
        for (int index = 1; index <= blocks; ++index) session.push(index * 480, 480);
        CHECK(std::abs(session.worker->stats().lagSec - lagBefore - blocks * 0.01) < 1e-9);
        session.tap->finish();
        session.backend.hold = false;
        const auto stats = session.complete();
        CHECK(stats.lagDropEvents == 0 && session.tap->stats().droppedBlocks == 0);
        if (blocks == 8) {
            CHECK(stats.tapEmergencyDrops == 0 && stats.fed16k == 1440 && session.dropped.empty());
            continue;
        }
        CHECK(stats.tapEmergencyDrops == 1 && stats.splices == 0 && session.tap->stats().dropOldestEvents == 1);
        CHECK(session.timeline.boundaries16k().empty() && session.archive.boundaries.empty());
        CHECK(session.tap->stats().droppedOldestSamples == 3360 && stats.fed16k == 480);
        CHECK(session.dropped.size() == 1 && session.dropped[0].begin16k == 160 && session.dropped[0].end16k == 1280);
        CHECK(!session.dropped[0].archived);
        CHECK(session.boundaries == std::vector<int64_t>{1280} && session.backend.boundaries.size() == 1);
        CHECK(session.backend.boundaries.front().at16k == 1280);
        CHECK(session.backend.boundaries.front().accepted == 160 && session.backend.feeds.back().first16k == 1440);
        CHECK(session.archive.continuous && session.archive.pcm.size() == 1600 && session.archive.pcm[500] == 0);
    }
}

void worker_emergency_drop_then_pts_gap_keeps_backend_contiguous()
{
    for (int keepMs : {20, 0}) {
        Session session(100);
        session.deps.lag = {200, keepMs, 10, 1, 80};
        session.backend.hold = true;
        session.push(0, 480);
        session.start();
        eventually([&] { return session.backend.accepts == 1; });
        for (int index = 1; index <= 9; ++index)
            session.push(index * 480 + (keepMs ? 960 : 0), 480);
        session.backend.hold = false;
        if (!keepMs) {
            eventually([&] { return session.resultCount == 1; });
            session.push(4800 + 960, 480);
        }
        const auto stats = session.complete();
        const int64_t end = keepMs ? 1280 : 1600;
        CHECK(stats.tapEmergencyDrops == 1 && stats.splices == 0 && stats.gapSamples == 960);
        CHECK(stats.received16k == (keepMs ? 1920 : 2080) && stats.fed16k == stats.received16k - (end - 160));
        CHECK(session.timeline.boundaries16k().empty() && session.boundaries == std::vector<int64_t>{end});
        CHECK(session.dropped.size() == 1 && !session.dropped[0].archived && session.dropped[0].end16k == end);
        CHECK(session.backend.contiguous && session.backend.boundaries.size() == 1);
        CHECK(session.backend.boundaries[0].at16k == end && session.backend.boundaries[0].accepted == 160);
        CHECK(session.backend.feeds.size() > 2 && session.backend.feeds[2].first16k == end);
        CHECK(session.archive.continuous && session.archive.pcm.size() == size_t(stats.received16k));
    }
}
#endif
} // namespace

int main(int argc, char **argv)
{
    try {
        CHECK(argc == 2);
        const std::string test = argv[1];
        if (test == "timeline_pause_boundaries_monotonic") timeline_pause_boundaries_monotonic();
#if SUBREC_TAP_HAS_FFMPEG
        else if (test == "worker_feeds_contiguous_16k") worker_feeds_contiguous_16k();
        else if (test == "worker_gap_fill_zero") worker_gap_fill_zero();
        else if (test == "worker_large_gap_limits_queued_silence") worker_large_gap_limits_queued_silence();
        else if (test == "worker_lag_drop_oldest_marks_boundary") worker_lag_drop_oldest_marks_boundary();
        else if (test == "worker_archive_receives_full_audio_before_drop") worker_archive_receives_full_audio_before_drop();
        else if (test == "worker_splice_forwards_boundary") worker_splice_forwards_boundary();
        else if (test == "worker_eof_flushes_backend") worker_eof_flushes_backend();
        else if (test == "worker_eof_keeps_queued_audio") worker_eof_keeps_queued_audio();
        else if (test == "worker_abort_skips_flush") worker_abort_skips_flush();
        else if (test == "worker_stop_during_close_no_cancel_after_close") worker_stop_during_close_no_cancel_after_close();
        else if (test == "worker_destructor_stops_running_thread") worker_destructor_stops_running_thread();
        else if (test == "worker_backend_failure_reports_once_and_keeps_draining") worker_backend_failure_reports_once_and_keeps_draining();
        else if (test == "worker_backend_throws_reports_internal_error") worker_backend_throws_reports_internal_error();
        else if (test == "worker_sink_throws_keeps_draining") worker_sink_throws_keeps_draining();
        else if (test == "worker_lag_policy_validation") worker_lag_policy_validation();
        else if (test == "worker_tap_emergency_drop") worker_tap_emergency_drop();
        else if (test == "worker_emergency_drop_then_pts_gap_keeps_backend_contiguous") worker_emergency_drop_then_pts_gap_keeps_backend_contiguous();
#endif
        else CHECK(false);
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
