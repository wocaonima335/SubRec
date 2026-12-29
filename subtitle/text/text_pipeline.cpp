#include "subtitle/text/text_pipeline.h"

namespace subtitle {

void TextPipeline::run(AsrResult &io) const
{
    for (const auto &stage : m_stages) {
        if (io.text.empty()) return;
        if (io.kind == AsrResultKind::Final || stage->handlesDrafts()) stage->apply(io);
    }
}

} // namespace subtitle
