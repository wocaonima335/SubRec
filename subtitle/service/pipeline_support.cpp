#include "subtitle/service/pipeline_support.h"

#include "capture/test_hook_gate.h"
#include "subtitle/service/subtitle_pipeline.h"

#include <QSettings>

namespace subtitle::detail {

QString testHook(const char *name)
{
    const auto value = capture::test::hookEnvironment(name);
    return value ? QString::fromUtf8(value) : QString{};
}

std::unique_ptr<QSettings> subtitleSettings()
{
    const auto ini = testHook("SUBREC_TEST_ASR_SETTINGS");
    if (!ini.isEmpty()) return std::make_unique<QSettings>(ini, QSettings::IniFormat);
    return std::make_unique<QSettings>("SubRec", "SubRec");
}

bool dropStaleStream(PipelineJob &job)
{
    if (!job.request.stream || !job.installed || job.installed(job.request.stream->modelId)) return false;
    job.request.stream.reset();
    qInfo() << "[SubDiag:stream] fallback utcMs=" << QDateTime::currentMSecsSinceEpoch()
            << "job=" << job.id << "reason=stale";
    return true;
}

} // namespace subtitle::detail
