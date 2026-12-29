#pragma once
// 旧管线（asr/pipeline=legacy）：声音先写临时文件，由独立识别程序 subrec-asr.exe 读取，
// SubtitleJobRunner 负责降级、看门狗和重启。行为冻结，只为对照保留。

#include "subtitle/service/subtitle_pipeline.h"

namespace subtitle {
std::unique_ptr<SubtitlePipeline> createLegacyPipeline(SubtitleStatus &status, QThread &thread);
}
