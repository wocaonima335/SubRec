#pragma once
// C 包流式假引擎独立参数表，不扩展冻结的 engine_fake.h。
#include "asr_engine.h"

namespace asrhost {
struct FakeStreamOptions {
    double streamRtf = 0;
    int streamCrashAt = -1; // 从 0 开始的句号；-1 关闭。
    int streamHang = -1;
    int streamRevise = 0; // 从 1 开始的结果次数；0 关闭，每句重新计数。
    int streamThrow = -1; // 指定句的进程内异常，模拟 F7。
    int streamLoadFail = 0; // 加载返回错误码；105 模拟可捕获的 OOM。
    uint32_t seed = 0;
};
subtitle::Status parseFakeStreamOptions(const std::string &, FakeStreamOptions &);
// 工厂选项作为缺省值；load 中非空的 StreamRequest.fakeOptions 覆盖该值。
std::unique_ptr<IStreamEngine> createFakeStreamEngine(const std::string &, subtitle::Status *);
} // namespace asrhost
