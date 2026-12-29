#pragma once
// 文字处理链的第一环：常用词纠正和词库（core/glossary.h），草稿和定稿都改。
// setGlossary 可在录制中调用，从下一条结果起生效；与 apply 同线程（字幕线程）。

#include "subtitle/core/glossary.h"
#include "subtitle/text/text_pipeline.h"

#include <vector>

namespace subtitle {

class GlossaryStage final : public ITextStage {
public:
    explicit GlossaryStage(std::vector<GlossaryEntry> glossary);
    void setGlossary(std::vector<GlossaryEntry> glossary);
    bool handlesDrafts() const noexcept override { return true; }
    void apply(AsrResult &io) override;

private:
    std::vector<GlossaryEntry> m_glossary;
};

} // namespace subtitle
