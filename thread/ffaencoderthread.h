#ifndef FFAENCODERTHREAD_H
#define FFAENCODERTHREAD_H

#include "ffthread.h"

#include <condition_variable>
#include <mutex>
#if defined(SUBREC_HAS_SUBTITLE)
#include <deque>
#include <memory>
namespace subtitle { class AudioTap; }
#endif

extern "C"
{
#include <libavformat/avformat.h>
#include <libavutil/time.h>
}

class FFAEncoder;
class FFAFrameQueue;
class FFMuxer;
class FFAFilter;
class RecorderSyncQueue;
class FFRecorder;

class FFAEncoderThread : public FFThread
{
public:
    FFAEncoderThread();
    virtual ~FFAEncoderThread() override;

    void init(FFAFilter *aFilter_,
              FFAEncoder *aEncoder_,
              FFMuxer *muxer_,
              FFAFrameQueue *frmQueue_,
              RecorderSyncQueue *syncQueue_,
              FFRecorder *recorder_ = nullptr);

#if defined(SUBREC_HAS_SUBTITLE)
    // Set before start, clear only after the audio worker has joined.
    void setAudioTap(std::shared_ptr<subtitle::AudioTap> tap);
    void requestSpliceAt(int64_t pts48k, bool isPause);
#endif
    void requestDrainStop();
    void requestAbort();
    void close();
    void wakeAllThread();
    void setStartTimeUs(int64_t us) { start_time_us = us; }

    void onPauseChanged(bool pauseFlag, int64_t ts_us);

protected:
    virtual void run() override;

private:
    void initEncoder(AVFrame *frame);
    void failEncoding(int error);
    void drainReadyAudioFrames();
#if defined(SUBREC_HAS_SUBTITLE)
    struct SpliceRequest {
        int64_t pts48k = 0;
        bool isPause = false;
    };
    bool peekSpliceRequest(SpliceRequest &request);
    bool takeSpliceRequest(SpliceRequest &request);
    void finishSpliceWithoutFrame(bool finishing);
    void pushAudioTapFrame(const AVFrame &frame,
                           int64_t pts48k,
                           int64_t frameEndPts48k,
                           int64_t frameSize48k);
#endif

private:
#if defined(SUBREC_HAS_SUBTITLE)
    std::shared_ptr<subtitle::AudioTap> m_audioTap;
    std::mutex m_spliceMutex;
    std::deque<SpliceRequest> m_spliceRequests;
    bool m_tapPaused = false;
    int64_t m_nextTapPts48k = AV_NOPTS_VALUE;
#endif
    FFAEncoder *aEncoder = nullptr;
    FFAFrameQueue *frmQueue = nullptr;
    FFMuxer *muxer = nullptr;
    AVRational audioTimeBase = {0, 1};
    int streamIndex = -1;
    FFAFilter *aFilter = nullptr;
    RecorderSyncQueue *syncQueue = nullptr;
    FFRecorder *recorder = nullptr;
    int64_t start_time_us = 0;
    int64_t last_apts = AV_NOPTS_VALUE;
    int64_t next_apts = AV_NOPTS_VALUE;
    std::atomic<bool> paused{false};
    int64_t pause_start_us{0};
    int64_t pause_accum_us{0};
    std::mutex pause_mutex;
    std::condition_variable pause_cv;
};

#endif // FFAENCODERTHREAD_H
