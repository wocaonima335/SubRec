#include "ffvencoderthread.h"

#include "encoder/ffvencoder.h"
#include "filter/ffvfilter.h"
#include "muxer/ffmuxer.h"
#include "opengl/ffglitem.h"
#include "queue/recordersyncqueue.h"
#include "queue/ffvframequeue.h"
#include "recorder/ffrecorder.h"

#include <QMetaObject>
#include <QString>
#if defined(SUBREC_HAS_SUBTITLE)
#include "subtitle/subtitle_clock.h"
#endif

extern "C" {
#include <libavutil/pixfmt.h>
}

FFVEncoderThread::FFVEncoderThread() {}

FFVEncoderThread::~FFVEncoderThread() {}

void FFVEncoderThread::init(FFVFilter *vFilter_,
                            FFVEncoder *vEncoder_,
                            FFMuxer *muxer_,
                            FFVFrameQueue *frmQueue_,
                            RecorderSyncQueue *syncQueue_,
                            FFRecorder *recorder_)
{
    vFilter = vFilter_;
    vEncoder = vEncoder_;
    muxer = muxer_;
    frmQueue = frmQueue_;
    syncQueue = syncQueue_;
    recorder = recorder_;
}

void FFVEncoderThread::wakeAllThread()
{
    requestAbort();
}

void FFVEncoderThread::requestDrainStop()
{
    qDebug() << "[FFVEncoderThread] requestDrainStop";
    if (vEncoder) {
        vEncoder->requestDrainStop();
    }
}

void FFVEncoderThread::requestAbort()
{
    qDebug() << "[FFVEncoderThread] requestAbort enter";
    m_stop.store(true, std::memory_order_release);
    if (frmQueue) {
        qDebug() << "[FFVEncoderThread] close frame queue for abort";
        frmQueue->close(MediaQueueCloseReason::RequestedStop);
    }
    if (vEncoder) {
        qDebug() << "[FFVEncoderThread] abort encoder";
        vEncoder->requestAbort();
    }
    qDebug() << "[FFVEncoderThread] requestAbort leave";
}

void FFVEncoderThread::close()
{
    if (vEncoder)
        vEncoder->close();
    streamIndex = -1;
    paused.store(false); first_after_resume.store(false);
    minimumCaptureUs.store(AV_NOPTS_VALUE); captureStalled.store(false);
}

void FFVEncoderThread::onPauseChanged(bool pausedFlag, int64_t ts_us)
{
    std::lock_guard<std::mutex> lk(pause_mutex);
    if (pausedFlag) {
        paused.store(true, std::memory_order_release);
    } else {
        minimumCaptureUs.store(ts_us);
        first_after_resume.store(true, std::memory_order_release);
        paused.store(false, std::memory_order_release);
    }
}

#if defined(SUBREC_HAS_SUBTITLE)
void FFVEncoderThread::publishHealth(const TickDecision *decision, int64_t mediaUs, bool stale,
                                   const subtitle::RecordingSlotContext *context)
{
    const auto counters = ticks.counters(); // owner thread only
    m_healthDrops.store(counters.slotCollisions + counters.laggedTicks, std::memory_order_relaxed);
    m_healthFrames.store(counters.frames, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(m_evidenceMutex);
    const auto now = subtitle::SteadyClock{}.nowMs();
    if (decision) {
        const auto kind = decision->kind == TickDecision::Kind::Lagged ? subtitle::RecordingSlot::Lagged :
            decision->kind == TickDecision::Kind::SlotCollision ?
                (stale ? subtitle::RecordingSlot::Stale : subtitle::RecordingSlot::Early) : subtitle::RecordingSlot::Accept;
        if (context) m_evidence.observe(now, mediaUs, kind, decision->tick, decision->skippedTicks, *context);
        else m_evidence.observe(now, mediaUs, kind, decision->tick, decision->skippedTicks);
    }
    // Metadata and event evidence are one coherent snapshot, including when the
    // GUI health timer runs between classification and encoder submission.
    m_evidence.advance(now, counters.frames,
                       counters.slotCollisions + counters.laggedTicks, !paused.load());
}

subtitle::RecordingEvidence FFVEncoderThread::healthEvidence() const
{
    std::lock_guard<std::mutex> lock(m_evidenceMutex);
    return m_evidence.snapshot();
}

#endif
void FFVEncoderThread::run()
{
    ticks.configure(kRecordFrameRate);
#if defined(SUBREC_HAS_SUBTITLE)
    static std::atomic<uint64_t> evidenceGeneration{0};
    {
        std::lock_guard<std::mutex> lock(m_evidenceMutex);
        m_evidence.reset(++evidenceGeneration);
    }
    publishHealth();
#endif
    missingStamps.store(0);
    AVFrame *lastFrame = nullptr;
    uint64_t stampDiagnostics = 0;
    uint64_t slotEventCount = 0;
    struct FrameCleanup { AVFrame *&frame; ~FrameCleanup() { av_frame_free(&frame); } } cleanup{lastFrame};
    ticks.setHoldFrameCallback([&](int64_t tick, int64_t) {
        if (!lastFrame || streamIndex < 0) return false;
        const int result = vEncoder->encode(lastFrame, streamIndex, tick, timeBase);
        if (result < 0) { failEncoding(result); return false; }
        if (syncQueue) syncQueue->observeVideoTick(tick, kRecordFrameRate);
        return true;
    });
    while (!m_stop) {
        if (!frmQueue)
            break;

        auto received = frmQueue->sharedState()->tryReceive();
        if (received.result == MediaQueueResult::Again) {
            if (captureStalled.load() && !paused.load() && !first_after_resume.load() && mediaClock)
                ticks.requestHoldover(mediaClock->nowMediaUs(), 1);
#if defined(SUBREC_HAS_SUBTITLE)
            publishHealth();
#endif
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }
        if (received.result == MediaQueueResult::Eof) {
            if (vEncoder && streamIndex >= 0) {
                qDebug() << "[FFVEncoderThread] frame queue finished, draining encoder";
                const int flushed = vEncoder->finish(streamIndex);
                if (flushed < 0) failEncoding(flushed);
            } else if (vEncoder) {
                qWarning() << "[FFVEncoderThread] frame queue finished without an initialized encoder";
                vEncoder->requestAbort();
            }
            break;
        }
        if (received.result != MediaQueueResult::Ok || received.item == nullptr)
            break;
        AVFrame *frame = received.item;
        if (AVFrameTraits::isNull(frame)) {
            AVFrameTraits::release(frame);
            break;
        }

        int64_t captureUs;
        if (!frameCaptureUs(frame, &captureUs)) {
            ++missingStamps;
            qWarning() << "[VideoClock] missing_capture_stamp count=" << missingStamps.load();
            AVFrameTraits::release(frame);
            failTimestamp("Video capture timestamp missing; P1-Z capture stamping is required.");
            break;
        }
        // Read-only timing telemetry: the stamp is the source-side value, while
        // this arrival time is sampled at the encoder consumer. The original
        // ddagrab PTS is retained for correlation, but its private first_pts
        // origin is not convertible to the absolute session clock here.
        const int64_t encoderArrivalUs = av_gettime_relative();
        const auto diagnosticIndex = ++stampDiagnostics;
        if (diagnosticIndex == 1 || diagnosticIndex % 300 == 0) {
            qInfo() << "[VideoClock] stamp_diagnostic index=" << diagnosticIndex
                    << "captureUs=" << captureUs
                    << "encoderArrivalUs=" << encoderArrivalUs
                    << "postStampDelayUs=" << (encoderArrivalUs - captureUs)
                    << "sourcePts=" << frame->pts
                    << "sourceTimeBase=" << frame->time_base.num << "/" << frame->time_base.den;
        }
        if (paused.load(std::memory_order_acquire) ||
            (minimumCaptureUs.load() != AV_NOPTS_VALUE && captureUs < minimumCaptureUs.load())) {
            AVFrameTraits::release(frame);
            continue;
        }
        const int64_t mediaUs = mediaClock ? mediaClock->mediaUs(captureUs) : AV_NOPTS_VALUE;
        const bool resumed = first_after_resume.exchange(false, std::memory_order_acquire);
        if (resumed) {
            frame->pict_type = AV_PICTURE_TYPE_I;
        }
        const int64_t prevLastTick = ticks.lastTick();
        const int64_t prevCaptureUs = ticks.lastCaptureUs();
        const auto staleBefore = ticks.counters().staleStamp;
        const auto decision = ticks.decidePaced(mediaUs, resumed);
#if defined(SUBREC_HAS_SUBTITLE)
        const subtitle::RecordingSlotContext evidenceContext{
            prevLastTick, prevCaptureUs,
            av_rescale_q(decision.tick, av_inv_q(kRecordFrameRate), AVRational{1, 1000000}),
            av_rescale_q(1, av_inv_q(kRecordFrameRate), AVRational{1, 1000000})};
        const TickDecision healthDecision = resumed
            ? TickDecision{TickDecision::Kind::Accept, decision.tick, 0} : decision;
        publishHealth(&healthDecision, mediaUs, ticks.counters().staleStamp != staleBefore, &evidenceContext);
#endif
        if (decision.kind == TickDecision::Kind::SlotCollision || decision.kind == TickDecision::Kind::Lagged) {
            // Diagnostics only (no behaviour change). Rate limit: first 50 events,
            // then every 100th, so a pathological run cannot flood the log.
            const auto eventIndex = ++slotEventCount;
            if (eventIndex <= 50 || eventIndex % 100 == 0) {
                const char *kind = decision.kind == TickDecision::Kind::Lagged ? "lagged"
                    : (ticks.counters().staleStamp != staleBefore ? "stale_stamp" : "early_slot");
                qInfo() << "[VideoClock] slot_event index=" << eventIndex << "kind=" << kind
                        << "us=" << mediaUs << "lastCaptureUs=" << prevCaptureUs
                        << "tick=" << decision.tick << "last=" << prevLastTick
                        << "skipped=" << decision.skippedTicks;
            }
        }
        if (diagnosticIndex == 1 || diagnosticIndex % 300 == 0 || resumed) {
            qInfo() << "[VideoClock] tick_diagnostic index=" << diagnosticIndex
                    << "mediaUs=" << mediaUs << "tick=" << decision.tick
                    << "resumed=" << resumed << "skipped=" << decision.skippedTicks;
        }
        if (!decision.accepted()) {
            AVFrameTraits::release(frame);
            if (decision.kind == TickDecision::Kind::SlotCollision) continue;
            failTimestamp("Invalid video session timestamp."); break;
        }
        if (streamIndex == -1 && (!vFilter || !vEncoder || !muxer || !initEncoder(frame))) {
            AVFrameTraits::release(frame);
            failTimestamp("Video encoder initialization failed."); break;
        }
        const int64_t vpts = decision.tick;

        // GPU ddagrab sources submit their yuv420p preview from the split graph. The encoder
        // receives the original D3D11 frame (and may download it internally), so submitting
        // it here would be rejected by PreviewBridge and could duplicate CPU previews.
        if (frame->format != AV_PIX_FMT_D3D11) {
            sendPreviewData(frame);
        }
        const int encoded = vEncoder->encode(frame, streamIndex, vpts, timeBase);
        if (encoded < 0) {
            AVFrameTraits::release(frame);
            failEncoding(encoded);
            break;
        }
        if (frame->pict_type == AV_PICTURE_TYPE_I &&
            minimumCaptureUs.load(std::memory_order_acquire) != AV_NOPTS_VALUE) {
            qInfo() << "[VEnc] resume keyframe pts=" << vpts;
            minimumCaptureUs.store(AV_NOPTS_VALUE, std::memory_order_release);
        }
        if (syncQueue) syncQueue->observeVideoTick(vpts, kRecordFrameRate);
        if (!lastFrame) lastFrame = av_frame_alloc();
        else av_frame_unref(lastFrame);
        if (!lastFrame || av_frame_ref(lastFrame, frame) < 0) {
            AVFrameTraits::release(frame); failTimestamp("Could not retain the last video frame."); break;
        }
        AVFrameTraits::release(frame);
    }
    ticks.setHoldFrameCallback({});
    const auto counts = ticks.counters();
    qInfo() << "[VideoClock] summary frames=" << counts.frames << "slotCollisions=" << counts.slotCollisions
            << "staleStamp=" << counts.staleStamp << "earlySlot=" << counts.earlySlot
            << "slotEvents=" << slotEventCount
            << "laggedTicks=" << counts.laggedTicks << "holdoverTicks=" << counts.holdoverTicks
            << "missing_capture_stamps=" << missingStamps.load();
}

void FFVEncoderThread::sendPreviewData(AVFrame *frame)
{
    PreviewBridge::instance().submitFrame(frame);
}

bool FFVEncoderThread::initEncoder(AVFrame *frame)
{
    frameRate = kRecordFrameRate;
    const bool initialized = vEncoder->initVideo(frame, frameRate);
    const VideoEncoderSelection selection = vEncoder->videoEncoderSelection();
    publishEncoderSelection(selection);

    AVCodecContext *codecContext = vEncoder->getCodecCtx();
    if (!initialized || !selection.success || !codecContext) {
        qWarning().noquote() << QStringLiteral("[FFVEncoderThread] encoder initialization failed detail=%1")
                                         .arg(selection.detail);
        return false;
    }

    timeBase = codecContext->time_base;
    muxer->addStream(codecContext);
    streamIndex = muxer->getVStreamIndex();
    if (streamIndex < 0) {
        qWarning() << "[FFVEncoderThread] muxer did not create a video stream";
        return false;
    }

    if (av_cmp_q(timeBase, av_inv_q(frameRate)) != 0) {
        qWarning() << "[VideoClock] encoder time base does not match session frame rate";
        return false;
    }
    return true;
}

void FFVEncoderThread::publishEncoderSelection(const VideoEncoderSelection &selection)
{
    if (!recorder) {
        return;
    }

    QMetaObject::invokeMethod(recorder,
                              "setSelectedVideoEncoder",
                              Qt::QueuedConnection,
                              Q_ARG(QString, selection.codecName),
                              Q_ARG(bool, selection.isHardware),
                              Q_ARG(QString, selection.detail));
}

void FFVEncoderThread::failEncoding(int error)
{
    m_stop.store(true);
    if (frmQueue) frmQueue->close(MediaQueueCloseReason::Error, error);
    if (recorder) {
        QMetaObject::invokeMethod(recorder, "setCaptureError", Qt::QueuedConnection,
                                  Q_ARG(QString, QStringLiteral("Video encoder failed (%1).").arg(error)),
                                  Q_ARG(QString, QStringLiteral("Recording stopped; check the output file.")));
        QMetaObject::invokeMethod(recorder, "stopOnCaptureError", Qt::QueuedConnection);
    }
    // Seal output even when the codec cannot flush; the muxer can drain prior packets.
    if (vEncoder) vEncoder->finish(streamIndex);
}

void FFVEncoderThread::failTimestamp(const char *reason)
{
    m_stop.store(true);
    if (frmQueue) frmQueue->close(MediaQueueCloseReason::Error, AVERROR(EINVAL));
    if (recorder) {
        QMetaObject::invokeMethod(recorder, "setCaptureError", Qt::QueuedConnection,
            Q_ARG(QString, QString::fromUtf8(reason)),
            Q_ARG(QString, QStringLiteral("Recording stopped; check capture timestamp integration.")));
        QMetaObject::invokeMethod(recorder, "stopOnCaptureError", Qt::QueuedConnection);
    }
    if (vEncoder) {
        if (streamIndex >= 0) vEncoder->finish(streamIndex);
        else vEncoder->requestAbort();
    }
}
