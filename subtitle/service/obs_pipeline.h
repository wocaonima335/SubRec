#pragma once
// 进程内管线（asr/pipeline=obs，默认）：声音只经过内存，识别引擎以 DLL 形式在本进程的后台线程运行，
// 跟不上时丢掉最旧的声音。每次录制一个 SubtitleSession。

#include "subtitle/service/subtitle_pipeline.h"

namespace subtitle {
// status 和 thread（已命名的字幕线程）须活得比管线久。
std::unique_ptr<SubtitlePipeline> createObsPipeline(SubtitleStatus &status, QThread &thread);
}
