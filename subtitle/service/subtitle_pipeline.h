#pragma once
// 字幕管线接口：把一次录制的声音变成字幕的一整套做法（怎样识别、怎样存盘、跟不上时怎么办）。
// SubtitleService 只认这个接口，按设置 asr/pipeline 选一条；一次录制开始后，管线不再更换。
//
// - 每条管线自己创建、持有它在字幕线程上运行的对象，管线之间互不引用。
// - 除 finish() 外，全部在界面线程调用，不得阻塞：需要字幕线程做的事只投递消息。
// - 管线在界面线程上把当前录制的状态写进 SubtitleStatus；其他录制（还在收尾的上一段）只报 jobProgress。
// 新管线：实现 SubtitlePipeline，在 SubtitleService 选择管线的那一处加上它。

#include "subtitle/core/glossary.h"
#include "subtitle/service/subtitle_diagnostics.h"
#include "subtitle/subtitle_types.h"

#include <QString>

#include <functional>
#include <memory>
#include <string>
#include <vector>

class QSettings;
class QThread;

namespace subtitle {
class AsrBackendFactory;
class AudioTap;
struct RecordingEvidence;

// 当前录制在界面上的样子（SubtitleService 的属性都从这里读）。由 SubtitleService 实现。
class SubtitleStatus {
public:
    virtual ~SubtitleStatus() = default;
    virtual void changed() = 0;                                  // 下面的字段改完后调用
    virtual void jobProgress(JobId id, const QString &state, int percent) = 0;
    virtual void showLine(const QString &confirmed, const QString &tentative) = 0;  // 每秒最多 4 次，安静一段时间后的第一次立即显示
    virtual void queueLine(const QString &confirmed, const QString &tentative) = 0; // 等下一次 4 Hz 刷新
    virtual void clearLine() = 0;                                // 立即清空
    virtual void setDeliveredSplices(uint64_t count) = 0;        // AutoTest 用

    JobId current = 0;
    bool recording = false, available = false;
    QString state = "off", reason, error, lastSrt;
    double progress = 0, lag = 0;
    int level = 0;                                               // SubtitleService::degradeLevel
};

struct PipelineConfig {
    QSettings &settings;
    LiveConfig live;
    AsrBackendFactory *backends = nullptr;
};

struct PipelineJob {
    JobId id = 0;
    QString video;
    std::shared_ptr<AudioTap> tap;
    EngineRequest request;
    LiveConfig live;
    QString mode;                                                // asr/mode："live" | "after"
    std::vector<GlossaryEntry> glossary;
    std::function<bool(const std::string &modelId)> installed;   // 模型是否还在；空 = 不检查
};

class SubtitlePipeline {
public:
    virtual ~SubtitlePipeline() = default;                       // 字幕线程已结束之后
    virtual void reload(const PipelineConfig &) = 0;             // 设置变了；对下一次录制生效
    virtual bool available() const = 0;
    virtual QString restingState(bool off) const = 0;            // 没有录制时的 state
    virtual void start(PipelineJob) = 0;
    virtual void stop(JobId, bool finalized) = 0;
    virtual void cancel(JobId) = 0;
    virtual void prepareShutdown() {}
    virtual void finish(int timeoutMs) = 0;                      // 字幕线程：收尾并停下，最多等这么久
    virtual ServiceDiagnostics diagnostics() const = 0;          // 当前录制
    // 只有部分管线支持的功能，默认不做任何事
    virtual void setGlossary(std::vector<GlossaryEntry>) {}      // 录制中更换词库
    virtual void onRecorderHealth(const RecorderHealth &, const RecordingEvidence *) {}
    virtual void restoreLive(JobId) {}
};

} // namespace subtitle
