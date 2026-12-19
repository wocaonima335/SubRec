#include "ffaencoderthread.h"

#include "encoder/ffaencoder.h"
#include "muxer/ffmuxer.h"
#include "queue/ffaframequeue.h"
#include "queue/recordersyncqueue.h"
#include "recorder/ffrecorder.h"

#include <QDebug>
#include <QMetaObject>
#include <algorithm>
#if defined(SUBREC_HAS_SUBTITLE)
#include "subtitle/tap/audio_tap.h"

void FFAEncoderThread::setAudioTap(std::shared_ptr<subtitle::AudioTap> tap)
{
    std::lock_guard<std::mutex> lock(m_spliceMutex);
    m_audioTap = std::move(tap);
    m_spliceRequests.clear();
    m_tapPaused = false;
    m_nextTapPts48k = AV_NOPTS_VALUE;
}
#endif

FFAEncoderThread::FFAEncoderThread() {}

FFAEncoderThread::~FFAEncoderThread() {}

void FFAEncoderThread::requestSpliceAt(int64_t pts48k, bool isPause)
{
#if defined(SUBREC_HAS_SUBTITLE)
    if (!m_audioTap) return;
    std::lock_guard<std::mutex> lock(m_spliceMutex);
    m_spliceRequests.push_back({pts48k, isPause});
#else
    (void)pts48k;
    (void)isPause;
#endif
}

void FFAEncoderThread::init(FFAFilter *aFilter_,
                            FFAEncoder *aEncoder_,
                            FFMuxer *muxer_,
                            FFAFrameQueue *frmQueue_,
                            RecorderSyncQueue *syncQueue_,
                            FFRecorder *recorder_)
{
    aEncoder = aEncoder_;
    muxer = muxer_;
    frmQueue = frmQueue_;
    aFilter = aFilter_;
    syncQueue = syncQueue_;
    recorder = recorder_;
}

void FFAEncoderThread::close()
{
    if (aEncoder)
        aEncoder->close();
    streamIndex = -1;
    last_apts = AV_NOPTS_VALUE;
    next_apts = AV_NOPTS_VALUE;
    paused.store(false, std::memory_order_release);
    pause_start_us = 0;
    pause_accum_us = 0;
#if defined(SUBREC_HAS_SUBTITLE)
    {
        std::lock_guard<std::mutex> lock(m_spliceMutex);
        m_spliceRequests.clear();
        m_tapPaused = false;
        m_nextTapPts48k = AV_NOPTS_VALUE;
    }
#endif
}

void FFAEncoderThread::wakeAllThread()
{
    requestAbort();
}

void FFAEncoderThread::requestDrainStop()
{
    qDebug() << "[AEncThread] requestDrainStop";
    if (aEncoder) {
        aEncoder->requestDrainStop();
    }
}

void FFAEncoderThread::requestAbort()
{
    m_stop.store(true, std::memory_order_release);
    if (frmQueue) {
        frmQueue->close(MediaQueueCloseReason::RequestedStop);
    }
    if (aEncoder) {
        aEncoder->requestAbort();
    }
}

void FFAEncoderThread::onPauseChanged(bool pauseFlag, int64_t ts_us)
{
    std::unique_lock<std::mutex> lk(pause_mutex);
    int64_t now = ts_us > 0 ? ts_us : av_gettime_relative();

    if (pauseFlag) {
        if (paused.load(std::memory_order_relaxed)) {
            return;
        }
        paused.store(true, std::memory_order_release);
#if defined(SUBREC_HAS_SUBTITLE)
        if (m_audioTap) m_audioTap->markSplice();
#endif
        pause_cv.notify_all();
        pause_start_us = now;
        qDebug() << "[AEncThread] paused at" << pause_start_us << "us";
    } else {
        if (!paused.load(std::memory_order_relaxed)) {
            return;
        }
#if defined(SUBREC_HAS_SUBTITLE)
        if (m_audioTap) m_audioTap->markSplice();
#endif
        paused.store(false, std::memory_order_release);
        pause_cv.notify_all();
        qDebug() << "[AEncThread] resumed at" << now << "us";
    }
}

void FFAEncoderThread::run()
{
#if defined(SUBREC_HAS_SUBTITLE)
    // Covers EOF, abort, invalid input and codec/sync errors.
    struct FinishTap {
        std::shared_ptr<subtitle::AudioTap> tap;
        ~FinishTap() { if (tap) tap->finish(); }
    } finishTap{m_audioTap};
#endif
    while (!m_stop) {
        auto received = frmQueue->receive();
        if (received.result == MediaQueueResult::Eof) {
            if (syncQueue) {
                syncQueue->finishAudio();
                drainReadyAudioFrames();
                if (m_stop.load()) break;
            }
#if defined(SUBREC_HAS_SUBTITLE)
            finishSpliceWithoutFrame(true);
#endif
            if (aEncoder) {
                qDebug() << "[AEncThread] frame queue finished, draining encoder";
                const int flushed = aEncoder->finish(streamIndex);
                if (flushed < 0) failEncoding(flushed);
            }
            break;
        }
        if (received.result != MediaQueueResult::Ok || received.item == nullptr) {
            qDebug() << "[AEncThread] receive exit result="
                     << mediaQueueResultName(received.result);
            break;
        }
        AVFrame *frame = received.item;
        if (AVFrameTraits::isNull(frame)) {
            AVFrameTraits::release(frame);
            break;
        }

        if (streamIndex == -1) {
            initEncoder(frame);
        }

        if (paused.load(std::memory_order_acquire)) {
            AVFrameTraits::release(frame);
            continue;
        }

        if (syncQueue) {
            const auto pushResult = syncQueue->pushAudioFrame(frame);
            AVFrameTraits::release(frame);
            if (pushResult == MediaQueueResult::Error) {
                qWarning() << "[AEncThread] sync queue push audio failed";
                break;
            }
            drainReadyAudioFrames();
            continue;
        }

        int64_t apts = next_apts == AV_NOPTS_VALUE ? 0 : next_apts;
        AVRational sampleTimeBase{1, frame->sample_rate > 0 ? frame->sample_rate : 1};
        int64_t step = av_rescale_q(frame->nb_samples, sampleTimeBase, audioTimeBase);
        if (step <= 0) {
            step = std::max<int64_t>(1, frame->nb_samples);
        }
        last_apts = apts;
        next_apts = apts + step;
#if defined(SUBREC_HAS_SUBTITLE)
        if (m_audioTap) {
            AVFrame tapFrame = *frame; // borrowed planes, no ref/allocation
            tapFrame.pts = av_rescale_q(apts, audioTimeBase, AVRational{1, 48000});
            const int64_t frameSize48k = std::max<int64_t>(
                1, av_rescale_q(frame->nb_samples, sampleTimeBase, AVRational{1, 48000}));
            pushAudioTapFrame(tapFrame, tapFrame.pts, tapFrame.pts + frameSize48k, frameSize48k);
        }
#endif
        const int encoded = aEncoder->encode(frame, streamIndex, apts, audioTimeBase);
        if (encoded < 0) {
            AVFrameTraits::release(frame);
            failEncoding(encoded);
            break;
        }
        AVFrameTraits::release(frame);
    }
}

void FFAEncoderThread::initEncoder(AVFrame *frame)
{
    if (!aEncoder || !muxer) {
        qWarning() << "[AEncThread] initEncoder failed: null encoder or muxer";
        return;
    }

    aEncoder->initAudio(frame);
    audioTimeBase = aEncoder->getCodecCtx()->time_base;
    muxer->addStream(aEncoder->getCodecCtx());
    streamIndex = muxer->getAStreamIndex();

    if (streamIndex < 0) {
        qWarning() << "[AEncThread] initEncoder failed: invalid stream index" << streamIndex;
    } else {
        qDebug() << "[AEncThread] initialized: streamIndex=" << streamIndex
                 << "timeBase=" << audioTimeBase.num << "/" << audioTimeBase.den;
    }

    if (syncQueue && aEncoder && aEncoder->getCodecCtx()) {
        syncQueue->configureAudio(aEncoder->getCodecCtx()->sample_fmt,
                                  aEncoder->getCodecCtx()->sample_rate,
                                  aEncoder->getCodecCtx()->ch_layout,
                                  std::max(1, aEncoder->getCodecCtx()->frame_size),
                                  audioTimeBase);
    }
}

void FFAEncoderThread::drainReadyAudioFrames()
{
    if (!syncQueue || !aEncoder || streamIndex < 0) {
        return;
    }

    while (true) {
        auto ready = syncQueue->takeReadyAudioFrame();
        if (ready.result == MediaQueueResult::Again
            || ready.result == MediaQueueResult::Eof) {
#if defined(SUBREC_HAS_SUBTITLE)
            finishSpliceWithoutFrame(ready.result == MediaQueueResult::Eof);
#endif
            return;
        }
        if (ready.result != MediaQueueResult::Ok || ready.item == nullptr) {
            qWarning() << "[AEncThread] sync queue receive exit result="
                       << mediaQueueResultName(ready.result);
            return;
        }

        AVFrame *readyFrame = ready.item;
        last_apts = readyFrame->pts;
        next_apts = readyFrame->pts + readyFrame->nb_samples;
#if defined(SUBREC_HAS_SUBTITLE)
        if (m_audioTap) {
            pushAudioTapFrame(*readyFrame,
                              readyFrame->pts,
                              readyFrame->pts + readyFrame->nb_samples,
                              readyFrame->nb_samples);
        }
#endif
        const int encoded = aEncoder->encode(readyFrame, streamIndex, readyFrame->pts, audioTimeBase);
        if (encoded < 0) {
            AVFrameTraits::release(readyFrame);
            failEncoding(encoded);
            return;
        }
        AVFrameTraits::release(readyFrame);
    }
}

#if defined(SUBREC_HAS_SUBTITLE)
bool FFAEncoderThread::peekSpliceRequest(SpliceRequest &request)
{
    std::lock_guard<std::mutex> lock(m_spliceMutex);
    if (m_spliceRequests.empty()) return false;
    request = m_spliceRequests.front();
    return true;
}

bool FFAEncoderThread::takeSpliceRequest(SpliceRequest &request)
{
    std::lock_guard<std::mutex> lock(m_spliceMutex);
    if (m_spliceRequests.empty()) return false;
    request = m_spliceRequests.front();
    m_spliceRequests.pop_front();
    return true;
}

void FFAEncoderThread::finishSpliceWithoutFrame(bool finishing)
{
    if (!m_audioTap) return;

    SpliceRequest request;
    while (peekSpliceRequest(request)) {
        if (!request.isPause && !finishing
            && m_nextTapPts48k != AV_NOPTS_VALUE) {
            return;
        }
        if (request.isPause && !finishing
            && m_nextTapPts48k != AV_NOPTS_VALUE
            && m_nextTapPts48k < request.pts48k) {
            return;
        }
        if (!takeSpliceRequest(request)) continue;
        m_audioTap->markSplice();
        m_tapPaused = request.isPause;
    }
}

void FFAEncoderThread::pushAudioTapFrame(const AVFrame &frame,
                                         int64_t pts48k,
                                         int64_t frameEndPts48k,
                                         int64_t frameSize48k)
{
    if (!m_audioTap) return;

    SpliceRequest request;
    while (peekSpliceRequest(request)) {
        if (request.isPause) {
            if (!m_tapPaused && pts48k <= request.pts48k - frameSize48k) break;
            if (!takeSpliceRequest(request)) continue;
            m_audioTap->markSplice();
            m_tapPaused = true;
            continue;
        }
        if (!takeSpliceRequest(request)) continue;
        m_audioTap->markSplice();
        m_tapPaused = false;
    }
    if (m_tapPaused) return;

    AVFrame tapFrame = frame;
    tapFrame.pts = pts48k;
    m_audioTap->push(tapFrame);
    m_nextTapPts48k = frameEndPts48k;

    if (peekSpliceRequest(request) && request.isPause
        && frameEndPts48k > request.pts48k - frameSize48k) {
        if (takeSpliceRequest(request)) {
            m_audioTap->markSplice();
            m_tapPaused = true;
        }
    }
}
#endif

void FFAEncoderThread::failEncoding(int error)
{
    m_stop.store(true);
    if (frmQueue) frmQueue->close(MediaQueueCloseReason::Error, error);
    if (recorder) {
        QMetaObject::invokeMethod(recorder, "setCaptureError", Qt::QueuedConnection,
                                  Q_ARG(QString, QStringLiteral("Audio encoder failed (%1).").arg(error)),
                                  Q_ARG(QString, QStringLiteral("Recording stopped; check the output file.")));
        QMetaObject::invokeMethod(recorder, "stopOnCaptureError", Qt::QueuedConnection);
    }
    // Seal output even when the codec cannot flush; the muxer can drain prior packets.
    if (aEncoder) aEncoder->finish(streamIndex);
}
