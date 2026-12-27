#pragma once

#include "subtitle/core/glossary.h"
#include "subtitle/runtime/asr_backend.h"
#include "subtitle/runtime/audio_archive_sink.h"
#include "subtitle/runtime/live_asr_worker.h"
#include "subtitle/runtime/offline_finalizer.h"
#include "subtitle/runtime/timeline_mapper.h"
#include "subtitle/service/subtitle_diagnostics.h"
#include "subtitle/subtitle_types.h"

#include <QObject>
#include <QString>

#include <memory>
#include <vector>

struct SubtitleSessionDeps {
    std::unique_ptr<subtitle::IAsrBackend> backend;
    std::unique_ptr<subtitle::IAudioArchiveSink> archive = std::make_unique<subtitle::NullAudioArchiveSink>();
    std::unique_ptr<subtitle::IOfflineSubtitleFinalizer> finalizer = std::make_unique<subtitle::NullOfflineSubtitleFinalizer>();
    std::unique_ptr<subtitle::ITimelineMapper> timeline = std::make_unique<subtitle::PauseTimelineMapper>();
    subtitle::IClock *clock = nullptr;
    subtitle::LagPolicy lag;
    std::vector<subtitle::GlossaryEntry> glossary; // 常用词纠正: corrects drafts and finals alike
};

class SubtitleSession : public QObject {
    Q_OBJECT
public:
    SubtitleSession(subtitle::JobId id, SubtitleSessionDeps deps, QObject *parent = nullptr);
    ~SubtitleSession() override;
    subtitle::ServiceDiagnostics diagnostics() const;
    bool isStopped() const;
    void shutdown(bool timedOut);

public slots:
    void start(QString mp4, std::shared_ptr<subtitle::AudioTap> tap, subtitle::EngineRequest request,
               subtitle::CueConfig cue, subtitle::LiveConfig live);
    void endRecording(bool mp4Finalized);
    void cancel();
    void setGlossary(std::vector<subtitle::GlossaryEntry> glossary); // from the next result on

signals:
    void stateChanged(subtitle::JobId id, QString state, double lagSeconds);
    void currentSplitChanged(subtitle::JobId id, QString confirmed, QString tentative);
    void finished(subtitle::JobId id, QString srtPath);
    void failed(subtitle::JobId id, int code, QString message);

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
