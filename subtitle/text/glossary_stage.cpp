#include "subtitle/text/glossary_stage.h"

#include <utility>

namespace subtitle {

GlossaryStage::GlossaryStage(std::vector<GlossaryEntry> glossary) : m_glossary(std::move(glossary)) {}

void GlossaryStage::setGlossary(std::vector<GlossaryEntry> glossary) { m_glossary = std::move(glossary); }

void GlossaryStage::apply(AsrResult &io)
{
    if (!m_glossary.empty()) applyGlossary(io.text, io.words, m_glossary);
}

} // namespace subtitle
