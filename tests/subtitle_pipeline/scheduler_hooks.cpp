#include "recorder/capture_scheduler.h"
#include "recorder/capture_session.h"
#include "recorder/ffrecorder.h"
#include "subtitle/legacy/ingest_worker.h"
#include "subtitle/legacy/pcm_spool.h"
#include "subtitle/legacy/asr_host_client.h"
#include "subtitle/live/local_agreement.h"
#include "subtitle/live/sentence_fixer.h"
#include "subtitle/live/subtitle_merger.h"
#include "subtitle/tap/audio_tap.h"
#include <QtTest>
#include <QTemporaryDir>
#include <QTimer>
#include <algorithm>
#include <array>
#include <cmath>
#include <thread>
#include <vector>

#if defined(SUBREC_TEST_LEGACY_AUDIO_SINK)
extern "C" decltype(av_opt_set_array) __real_av_opt_set_array;
extern "C" int __wrap_av_opt_set_array(void *object, const char *name, int flags, unsigned first,
                                        unsigned count, AVOptionType type, const void *value)
{
    const auto result = __real_av_opt_set_array(object, name, flags, first, count, type, value);
    if (result != AVERROR_OPTION_NOT_FOUND || qstrcmp(name, "sample_formats") != 0
        || type != AV_OPT_TYPE_SAMPLE_FMT || first != 0 || count != 1 || !value)
        return result;
    return av_opt_set_bin(object, "sample_fmts", static_cast<const uint8_t *>(value), sizeof(AVSampleFormat), flags);
}
#endif

// Uses the existing lifecycle friend seam; no capture devices or codecs are opened.
class CaptureLifecycleTest {
public:
    static std::shared_ptr<subtitle::AudioTap> sessionTap(const CaptureScheduler &scheduler)
    {
        return scheduler.m_session->m_audioTap;
    }
    static void configure(CaptureScheduler &scheduler, QString directory, bool rejectConfig,
                          bool rejectOpen, bool finalized, bool audioEnabled = true)
    {
        scheduler.m_testConfigHook = [=](CaptureConfig *config) {
            config->outputPath = directory;
            config->outputFileName = QStringLiteral("hook.mp4");
            config->audioEnabled = audioEnabled;
            return rejectConfig ? failure() : CaptureStartResult::success();
        };
        scheduler.m_testOpenerHook = [=](CaptureSession &session, auto complete) {
            session.m_startFailed = rejectOpen;
            session.m_starting = false;
            session.m_started = !rejectOpen;
            session.m_subtitleMuxerFinalized = finalized;
            complete(rejectOpen ? failure() : CaptureStartResult::success());
        };
    }
    static CaptureStartResult failure()
    {
        CaptureError error;
        error.userMessage = QStringLiteral("injected subtitle hook startup failure");
        return CaptureStartResult::failure(error);
    }
};
namespace {
struct Hook : subtitle::RecordingAudioHook {
    CaptureScheduler &scheduler;
    int begins = 0, ends = 0;
    bool finalized = false;
    std::filesystem::path path;
    explicit Hook(CaptureScheduler &s) : scheduler(s) {}
    ~Hook() override { scheduler.stop(); scheduler.setRecordingAudioHook(nullptr); }
    std::shared_ptr<subtitle::AudioTap> beginRecording(const std::filesystem::path &video) noexcept override
    {
        // Reentrant state() would deadlock if begin/end ran under m_mutex.
        (void)scheduler.state();
        ++begins; path = video;
        return std::make_shared<subtitle::AudioTap>();
    }
    void endRecording(bool result) noexcept override
    {
        (void)scheduler.state();
        ++ends; finalized = result;
    }
};

struct MixedAudio {
    FFRecordContextType::FFRecorderPrivate &pipeline;
    FFAFrameQueue &input;
    std::thread drain;
    int64_t nextCaptureUs = 0;

    explicit MixedAudio(FFRecorder &recorder)
        : pipeline(*recorder.getContext()), input(*recorder.getADecoderFrmQueue(A_AUDIO)) {}

    void start(const std::shared_ptr<subtitle::AudioTap> &tap)
    {
        input.start();
        pipeline.aFilterEncoderFrmQueue->start();
        pipeline.aEncoderPktQueue->start();
        pipeline.syncQueue->reset();
        pipeline.aEncoder->init(pipeline.aEncoderPktQueue);
        pipeline.aEncoderThread->init(pipeline.aFilter, pipeline.aEncoder, pipeline.muxer,
                                      pipeline.aFilterEncoderFrmQueue, pipeline.syncQueue);
        pipeline.aEncoderThread->setAudioTap(tap);
        drain = std::thread([this] {
            for (;;) {
                auto packet = pipeline.aEncoderPktQueue->receive();
                if (!packet.ok()) break;
                FFPacketTraits::release(packet.item);
            }
        });
        nextCaptureUs = av_gettime_relative();
        pipeline.mediaClock.start(nextCaptureUs);
        pipeline.aFilterThread->configureMix(true, nextCaptureUs, &pipeline.mediaClock);
        pipeline.aFilterThread->startEncoder();
        pipeline.aFilterThread->start();
        pipeline.aEncoderThread->start();
    }

    void feed(int durationMs)
    {
        const auto endUs = nextCaptureUs + durationMs * 1000;
        while (nextCaptureUs < endUs) {
            const auto waitUs = nextCaptureUs + 10000 - av_gettime_relative();
            if (waitUs > 0) QTest::qWait(int((waitUs + 999) / 1000));
            auto *frame = av_frame_alloc();
            if (!frame) qFatal("frame allocation");
            frame->format = AV_SAMPLE_FMT_FLTP;
            frame->sample_rate = 48000;
            frame->nb_samples = 480;
            frame->time_base = {1, 1000000};
            frame->pts = nextCaptureUs;
            av_channel_layout_default(&frame->ch_layout, 2);
            if (av_frame_get_buffer(frame, 0) < 0) qFatal("frame buffer");
            for (int channel = 0; channel < 2; ++channel) {
                auto *samples = reinterpret_cast<float *>(frame->data[channel]);
                for (int sample = 0; sample < frame->nb_samples; ++sample)
                    samples[sample] = sample % 48 < 24 ? 0.65f : -0.65f;
            }
            input.enqueue(frame);
            av_frame_free(&frame);
            nextCaptureUs += 10000;
        }
    }

    bool finish()
    {
        input.sendFinish();
        return pipeline.aFilterThread->waitFor(std::chrono::seconds(3))
            && pipeline.aEncoderThread->waitFor(std::chrono::seconds(3));
    }

    ~MixedAudio()
    {
        pipeline.aFilterThread->stop();
        pipeline.aFilterThread->wakeAllThread();
        pipeline.aEncoderThread->requestAbort();
        pipeline.aFilterThread->wait();
        pipeline.aEncoderThread->wait();
        if (drain.joinable()) drain.join();
        pipeline.aFilterThread->stopEncoder();
        pipeline.aFilterThread->configureMix(false);
        pipeline.aEncoderThread->setAudioTap({});
        pipeline.aEncoderThread->close();
        pipeline.muxer->close();
    }
};
}
class SchedulerHookTests : public QObject {
    Q_OBJECT
private slots:
    void lifecycle()
    {
        QTemporaryDir directory;
        auto &recorder = FFRecorder::getInstance();
        auto &scheduler = recorder.captureScheduler();
        Hook hook(scheduler);
        scheduler.setRecordingAudioHook(&hook);
        for (bool finalized : {true, false}) {
            CaptureLifecycleTest::configure(scheduler, directory.path(), false, false, finalized);
            QVERIFY(scheduler.start());
            QTRY_COMPARE(scheduler.state(), CaptureSchedulerState::Running);
            scheduler.stop();
            QCOMPARE(hook.finalized, finalized);
            QCOMPARE(hook.begins, hook.ends);
        }
        QCOMPARE(hook.begins, 2);
        QCOMPARE(QString::fromStdString(hook.path.u8string()), directory.filePath("hook.mp4"));
        scheduler.stop(); // double stop must not end the subtitle job twice
        QCOMPARE(hook.ends, 2);
        CaptureLifecycleTest::configure(scheduler, directory.path(), true, false, false);
        QVERIFY(!scheduler.start());
        QCOMPARE(hook.begins, 2); QCOMPARE(hook.ends, 2);
        CaptureLifecycleTest::configure(scheduler, directory.path(), false, true, false);
        QVERIFY(scheduler.start());
        QTRY_COMPARE(scheduler.state(), CaptureSchedulerState::Failed);
        QCOMPARE(hook.begins, 3); QCOMPARE(hook.ends, 3); QVERIFY(!hook.finalized);
        scheduler.stop();
        QCOMPARE(hook.ends, 3);
        CaptureLifecycleTest::configure(scheduler, directory.path(), false, false, true, false);
        QVERIFY(scheduler.start());
        QTRY_COMPARE(scheduler.state(), CaptureSchedulerState::Running);
        scheduler.stop();
        QCOMPARE(hook.begins, 3); QCOMPARE(hook.ends, 3); // video-only
        scheduler.setRecordingAudioHook(nullptr);
    }
    void scheduler_pause_splices()
    {
        using namespace subtitle;
        qRegisterSubtitleMetaTypes();
        qputenv("SUBREC_AUTOTEST_SCENARIO", "subtitle_pipeline");
        qunsetenv("SUBREC_TEST_ASR_TIME_SCALE");
        QVERIFY(avcodec_find_encoder(AV_CODEC_ID_AAC));
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        auto &recorder = FFRecorder::getInstance();
        auto &scheduler = recorder.captureScheduler();
        Hook hook(scheduler);
        scheduler.setRecordingAudioHook(&hook);
        CaptureLifecycleTest::configure(scheduler, directory.path(), false, false, true);
        QVERIFY(scheduler.start());
        QTRY_COMPARE(scheduler.state(), CaptureSchedulerState::Running);
        auto tap = CaptureLifecycleTest::sessionTap(scheduler);
        QVERIFY(tap);
        QCOMPARE(scheduler.subtitleSplices(), uint64_t(0));

        SteadyClock clock;
        auto spool = std::make_shared<PcmSpool>();
        const auto wav = directory.filePath("audio.wav");
        QVERIFY(spool->create(std::filesystem::u8path(wav.toUtf8().toStdString())).ok());
        IngestWorker ingest(tap, spool, clock);
        QVERIFY(ingest.start().ok());
        SubtitleDocument document;
        SentenceFixer fixer{FixerRules{}};
        LocalAgreement agreement{2, 300};
        SubtitleMerger merger{document, {}, fixer, agreement, clock};
        AsrHostClient host(ASR_EXE);
        host.setExtraArguments({"--engine=fake", "--fake=rtf=0.01"});
        QSignalSpy ready(&host, &AsrHostClient::ready), loaded(&host, &AsrHostClient::loaded);
        QSignalSpy errors(&host, &AsrHostClient::failed), done(&host, &AsrHostClient::jobDone);
        connect(&host, &AsrHostClient::finalReady, &host,
                [&](const FinalSegment &segment) { merger.onFinal(segment); });
        host.start(true);
        QTRY_VERIFY_WITH_TIMEOUT(!ready.empty(), 3000);
        EngineRequest request;
        request.engineId = "fake";
        request.vad.minSpeechMs = request.vad.minSilenceMs = 64;
        request.vad.speechPadMs = 0;
        LiveConfig live;
        live.partialIntervalMs = 0;
        live.appendThrottleMs = 20;
        host.load(request, live);
        QTRY_VERIFY_WITH_TIMEOUT(!loaded.empty(), 3000);
        host.open(1, wav, 0, 0, true);
        std::vector<int64_t> splices;
        int64_t committedAtPause = -1;
        auto forward = [&] {
            const auto splice = spool->takeSplice();
            const auto committed = spool->committedSamples();
            if (splice >= 0 && splices.size() % 2 == 0) {
                committedAtPause = committed;
                qInfo() << "[SubtitlePipeline] pause splice=" << splice << "committed=" << committedAtPause;
                QVERIFY(committedAtPause >= splice);
            }
            host.append(1, committed);
            if (splice < 0) return;
            splices.push_back(splice);
            merger.onSplice(splice);
            host.splice(1, splice);
        };
        QTimer poll;
        connect(&poll, &QTimer::timeout, &poll, forward);
        poll.start(20);

        std::vector<int64_t> pausesUs;
        const std::array<int, 3> pauseDurationsMs{500, 500, 80};
        {
            MixedAudio audio(recorder);
            QCOMPARE(recorder.getMuxer()->init(hook.path.u8string()), 0);
            audio.start(tap);
            for (const int pauseDurationMs : pauseDurationsMs) {
                audio.feed(1200);
                scheduler.pause();
                QCOMPARE(scheduler.state(), CaptureSchedulerState::Paused);
                QVERIFY(recorder.mediaClock().isPaused());
                const int64_t pauseUs = recorder.mediaClock().nowMediaUs();
                pausesUs.push_back(pauseUs);
                const auto pauseSpliceCount = splices.size();
                QElapsedTimer pauseTimer;
                pauseTimer.start();
                audio.feed(pauseDurationMs);
                if (pauseDurationMs >= 200) {
                    QTRY_VERIFY_WITH_TIMEOUT(splices.size() > pauseSpliceCount, 2000);
                    QTest::qWait(150);
                    QCOMPARE(spool->committedSamples(), committedAtPause);
                    QCOMPARE(scheduler.state(), CaptureSchedulerState::Paused);
                }
                scheduler.resume();
                if (pauseDurationMs < 200)
                    QVERIFY2(pauseTimer.elapsed() < 200, "rapid pause/resume exceeded 200 ms");
                QCOMPARE(scheduler.state(), CaptureSchedulerState::Running);
                QVERIFY(!recorder.mediaClock().isPaused());
            }
            audio.feed(1200);
            QVERIFY(audio.finish());
        }
        QVERIFY(ingest.join(std::chrono::seconds(3)));
        QVERIFY(ingest.lastError().ok());
        poll.stop();
        forward();
        host.finish(1, spool->committedSamples());
        QVERIFY2(recorder.captureError().isEmpty(), qPrintable(recorder.captureError()));
        QVERIFY(tap->stats().pushed > 0);
        QCOMPARE(tap->stats().splices, uint64_t(6));
        QCOMPARE(tap->stats().droppedBlocks, uint64_t(0));
        QCOMPARE(tap->stats().formatRejects, uint64_t(0));
        QCOMPARE(scheduler.subtitleSplices(), uint64_t(6));
        scheduler.stop();
        QCOMPARE(scheduler.subtitleSplices(), uint64_t(6));
        QCOMPARE(splices.size(), size_t(6));

        double maxDeviationMs = 0;
        for (size_t index = 0; index < splices.size(); ++index) {
            const double mediaMs = pausesUs[index / 2] / 1000.0;
            const double spoolMs = double(splices[index]) / kAsrSamplesPerMs;
            const double deltaMs = spoolMs - mediaMs;
            maxDeviationMs = std::max(maxDeviationMs, std::abs(deltaMs));
            qInfo().noquote() << QStringLiteral("[SubtitlePipeline] cycle=%1 %2 mediaMs=%3 spoolMs=%4 deltaMs=%5")
                .arg(index / 2 + 1).arg(index % 2 ? "resume" : "pause")
                .arg(mediaMs, 0, 'f', 3).arg(spoolMs, 0, 'f', 4).arg(deltaMs, 0, 'f', 4);
        }
        QTRY_VERIFY_WITH_TIMEOUT(!done.empty() || !errors.empty(), 3000);
        QVERIFY(errors.empty());
        QVERIFY(!done.empty());
        host.stop(500);
        const auto &cues = document.cues();
        QVERIFY(cues.size() >= 3);
        for (const auto &cue : cues) {
            QVERIFY(cue.beginMs < cue.endMs);
            for (const auto splice : splices) {
                const auto spliceMs = asrSamplesToMs(splice);
                QVERIFY(cue.endMs <= spliceMs || cue.beginMs >= spliceMs);
            }
        }
        qInfo() << "[SubtitlePipeline] non-crossing cues=" << cues.size() << "maxDeviationMs=" << maxDeviationMs;
        QVERIFY2(maxDeviationMs <= 30.0, "spool splice differs from paused media time by more than 30 ms");
    }
};
QTEST_GUILESS_MAIN(SchedulerHookTests)
#include "scheduler_hooks.moc"
