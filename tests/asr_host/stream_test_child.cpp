// 流式故障注入子进程；不经过宿主协议，不下载模型。
#include "asr_engine.h"
#include <cstdio>
#include <string>

int main(int argc, char **argv)
{
    const bool gate = argc > 1 && std::string(argv[1]) == "gate";
    subtitle::Status st;
    auto engine = asrhost::createStreamEngine("fake", gate ? "" : "streamCrashAt=1", &st);
    if (gate) return !engine && st.code == subtitle::ErrorCode::EngineUnknown ? 0 : 1;
    if (!engine) return 2;
    asrhost::StreamRequest request;
    request.engineId = "fake";
    if (!engine->load(request, nullptr).ok()) return 3;
    engine->begin(0);
    engine->decodeAvailable();
    std::puts("first utterance survived");
    std::fflush(stdout);
    engine->begin(1600);
    engine->decodeAvailable();
    return 4;
}
