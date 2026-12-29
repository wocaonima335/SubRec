#pragma once
// 文字处理链：识别结果进入排版（SubtitleMerger）之前，依次经过的文字处理环节。只用于进程内管线。
// 新的文字处理功能写成一个 ITextStage，在 SubtitleSession 里 add() 到链上，不用改识别、排版和存盘。
//
// - 环节按 add() 的先后执行。草稿只经过 handlesDrafts() 为 true 的环节，定稿经过全部环节。
// - 环节改写 text 时要让 words 继续逐字对应（排版按每个字的时间分行，见 applyGlossary 的 words 版本）。
// - 丢弃一句 = 把 text 清空：后面的环节不再执行，排版照常收到它并记为已丢弃，时间轴照常推进。
// - 文本规整、去误识别、合并短句（SentenceFixer）不在链内：它们与旧管线共用，在链之后执行。
// 线程：只在字幕线程使用；单个环节应在 1 ms 内返回，不做文件和网络操作。

#include "subtitle/runtime/asr_backend.h"

#include <memory>
#include <utility>
#include <vector>

namespace subtitle {

class ITextStage {
public:
    virtual ~ITextStage() = default;
    virtual bool handlesDrafts() const noexcept = 0;
    virtual void apply(AsrResult &io) = 0;
};

class TextPipeline {
public:
    // 返回加进去的环节本身，便于之后调整它的设置；所有权归链。
    template<class Stage>
    Stage &add(std::unique_ptr<Stage> stage)
    {
        auto &added = *stage;
        m_stages.push_back(std::move(stage));
        return added;
    }
    void run(AsrResult &io) const;

private:
    std::vector<std::unique_ptr<ITextStage>> m_stages;
};

} // namespace subtitle
