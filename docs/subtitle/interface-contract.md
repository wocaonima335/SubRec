# AI 字幕：模块接口约定（原 `design-live-v2.md` §10，迁入仓库维护）

状态：2026-12（T14 / WP-3.1）。本文取代仓库外 `design-live-v2.md` §10 成为 M0 接口约定的权威版本（用户批准迁入），
此后凡 M0 头文件追加，都在同一变更里更新本文、`ipc-protocol.md` 与 `work-packages.md`。
- 附录 A 是 `design-live-v2.md` §10 的迁入原文（2026-11-21 v2，正文未改动，仅标题降级），记录 M0 冻结时的接口草案；
- §0–§12 是在它之上的增量：G2 追认的 rec 修复（1aef1cd）与 T14 落地的流式通道追加 A1–A9，供 T16–T21 对照实现。
- 代码中的头文件是最终契约；本文与头文件不一致时以头文件为准，并应同时修正本文。
- T22（整合审查，2026-12）按 T16–T21 的实际实现更新了 §0 A6、§5、§6 第 6 条、§9、§10、§12，并新增 §13（F1–F17 回退场景与用例对照）。
  相关文档：流式模型选型与分发见 `g1-stream-model-decision.md`（G1 决议）；伪流式回退路径的冻结声明与 187 项回归清单见
  `pseudo-stream-freeze.md`（T02，T22 合入）。

引用约定：`O15` = 双通道设计稿 `O15-dual-channel-draft-v2.md`；`T03` = M0 追加申请正式稿 `T03-M0-header-append-draft.md`；
`v3` = `SubRec-streaming-plan-schedule-v3.md`（均在仓库外，只作出处）。

## 0. A1–A9 定稿决策表

全部为**纯追加**：既有成员、签名、默认值、语义、`Message` 既有备选顺序、`kProtocolVersion = 2` 均未改动。
新字段缺省时编码与 89902bd 逐字节一致（测试见 §2）。

| # | 头文件 | 追加（定稿签名 / 字段） | 关键决策（T14 拍板） | 缺省 / 默认值 | 提供方 → 使用方 | 下游 |
|---|---|---|---|---|---|---|
| A1 | `subtitle/host/asr_protocol.h` `Hello` | `std::vector<std::string> features;` | 子→主；空时不编码 | 空 = 旧宿主 / 无扩展能力 | C → D | T16、T19 |
| A2 | 同上 `Loaded` | `std::optional<int64_t> streamLoadMs;` `std::string streamFallbackReason;` | **streamLoadMs 用 `std::optional`**：区分「未请求流式」与「加载成功耗时 0 ms」；**streamFallbackReason 用 `std::string`**（空 = 无回退），与既有 `fallbackReason` 同型 | nullopt / 空；缺省不编码 | C → D | T16、T19 |
| A3 | 同上，新 `StreamMsg`；`Message` | `struct StreamMsg { StreamUpdate seg; };` `Message` 末尾追加 `StreamMsg`（type `"stream"`） | 仿 `PartialMsg { PartialSegment seg; }`；**`fault` 放进 `StreamUpdate`**（见 A4），由 `seg.fault` 透传到 `streamReady`，不另设信号 | 必需 `jobId/utt/b16k/upto16k`；`fault` 空时不编码 | C → D | T16、T19 |
| A4 | `subtitle/subtitle_types.h` | `struct StreamRequest`（含嵌套 `Endpoint`）；`struct StreamUpdate`；`EngineRequest::stream`（`std::optional<StreamRequest>`） | `StreamUpdate` 字段名沿用 O15（`job`、`begin16k`），**追加 `std::string fault`**；`StreamRequest` 定义在 `EngineRequest` 之前（`optional` 需完整类型） | `stream` nullopt = 不启用；`threads=1`；`endpoint` 2400/500/10000 ms | D/E → C | T16、T19、T21 |
| A5 | 同上 `LoadSample` | `std::optional<double> streamLagSec;` | **选 `std::optional`，不用哨兵**：与 `<optional>` 对齐；0 是合法值、负数哨兵会被均值/最大值等数值计算误吃，optional 强制使用方显式判断；`RecordingHealthWindow` 的 `deque<LoadSample>` 不受影响 | nullopt =「无值」，不计时 | D（runner 填写）→ W（`DegradeController` 读取） | T19、T20 |
| A6 | `subtitle/live/degrade_controller.h` `DegradeThresholds` | `double l0l1StreamLagSec = 3.0; int l0l1StreamLagHoldMs = 10000; int streamProbationMs = 30000; int streamRecoverHoldMs = 120000;` | **streamLag 迁移写在 `tickImpl`**，两个 `tick` 重载共用；无值时完全等于旧行为。T14 原定 probation / recoverHold 由 runner 读取；**T20 实际在 `degrade_controller.cpp` 内读取并执行**（见 §6 第 6 条），头文件注释「DegradeController 不读」已过时（冻结头文件，待下次 M0 追加时更正注释） | 数值均为暂定（S1 / PC3 校准） | W → D | T20 |
| A7 | `subtitle/host/asr_host_client.h` | 信号 `void streamReady(subtitle::StreamUpdate);` 方法 `QStringList hostFeatures() const;` | 存储放 `.cpp` 的 `ClientState`（头文件 `private:` 未标「归实现方」，不动）；`ready` 签名不变 | `hostFeatures()` 在发 `ready` 前填好，每次 `start` 清空 | D → D | T19 |
| A8 | `subtitle/live/subtitle_merger.h` | `void onStream(const StreamUpdate &);` `uint64_t streamRevisions() const;` | 返回类型 `uint64_t`（与既有计数同型）；T14 为桩：只记录、计修订，不改显示 | 0 | H → D | T17 |
| A9 | `subtitle/service/subtitle_diagnostics.h` | `RunnerProgressDiagnostics` 追加 4 个 `std::atomic`：`streamN`、`streamLagMaxSec`（`double`）、`streamRevisions`、`streamKills`；`ServiceDiagnostics` 追加同名 4 个普通值 + `std::string streamFallbackReason` | **字符串与原子镜像分离**：`streamFallbackReason` 只进普通值快照 `ServiceDiagnostics`，`RunnerProgressDiagnostics` 仍是纯 `std::atomic`、无锁；补 `#include <string>` | 0 / 空 | D → AutoTest | T18、T19 |

附带追加（G2 批准）与追认：

| # | 位置 | 内容 | 说明 |
|---|---|---|---|
| X1 | `subtitle/subtitle_types.h` | `#include <optional>` | A4、A5 需要 |
| X2 | `subtitle/host/subtitle_metatypes.h` | `Q_DECLARE_METATYPE(subtitle::StreamUpdate)`；`qRegisterSubtitleMetaTypes()` 末尾追加 `qRegisterMetaType<subtitle::StreamUpdate>()` | `streamReady` 走 Queued 连接 / `QVariant` / `QSignalSpy` 时必需；按既有写法 |
| G2 | `degrade_controller.h`、`subtitle_job_runner.h`、`subtitle_service.h`、新 `recording_health.h` | rec 误判修复 1aef1cd（本仓库 `c7f6484`）的追加 | 用户 G2 追认并入基线，见 §1.2 |
| 注释 | `degrade_controller.h` 头注释 | 追加 streamLag 迁移规则与 1aef1cd 生产路径说明 | 只加注释行，原注释未改 |

未采纳：备选 A10（`SetLevel::stream`）、A11（`HostWatchdog::onIntentionalRestart()`）按 v3 D3 不采纳，本次未追加。

## 1. 审批记录与治理

### 1.1 用户批准（原话）

- 「批准 G0：同意 v3 计划，只做方案 C，定稿保持 SenseVoice，接受止损规则，只在本地合入」
- 「预批冻结头文件追加字段申请 A1–A9」
- 「批准 G2：追认 rec 修复（1aef1cd）对冻结头文件的追加并入基线」
- 「批准 G2：一并批准 subtitle_types.h 补 <optional> 和 subtitle_metatypes.h 补 StreamUpdate 元类型声明」
- 「批准把 design-live-v2.md §10 接口约定迁进仓库 docs/subtitle/ 维护」

O15 §6.5 第 2 步建议的「提供方 / 使用方逐项签字」未见记录；以上用户批准作为本次合入依据（T03 §1.0 已提示）。

### 1.2 rec 误判修复 1aef1cd：G2 追认并入基线

1aef1cd（`ai-subtitle-rec-false-positive` 分支）在本仓库历史中的等价提交为 `c7f6484`（`git patch-id` 相同，T03 §2.0），
已在 T14 基线 89902bd 之内。追认范围（全部纯追加，既有成员未改）：

| 头文件 | 追加 | 契约要点 |
|---|---|---|
| `subtitle/live/degrade_controller.h` | 前置声明 `struct RecordingHealthDecision;`；公共重载 `tick(const LoadSample &, const RecordingHealthDecision &)`；私有 `tickImpl(const LoadSample &, const RecordingHealthDecision *)` | 原 `tick(const LoadSample &)` 契约不变（内部 `tickImpl(s, nullptr)`，rec 仍按原始计数判定）；新重载的 rec 判定取 `RecordingHealthDecision::unhealthy`。Runner 有录制证据时走新重载（生产路径） |
| `subtitle/service/subtitle_job_runner.h` | `void onHealthSample(subtitle::RecorderHealth, const subtitle::RecordingEvidence &);`（普通 public，不是槽） | 原槽 `onHealthSample(RecorderHealth)` 不变；取成员函数地址会二义，现有代码无此用法 |
| `subtitle/service/subtitle_service.h` | `void onRecorderHealth(const subtitle::RecorderHealth &, const subtitle::RecordingEvidence &);` | 原单参数版本不变；`main.cpp` 生产调用点已用新重载 |
| `subtitle/live/recording_health.h`（新） | `RecordingSlot`、`RecordingSlotContext`、`RecordingLoss`、`RecordingEvidence`、`RecordingEvidenceCollector`、`RecordingHealthDecision`、`RecordingHealthWindow` | 不依赖 Qt/FFmpeg，进 `subtitle_header_check_pure`；被 `thread/ffvencoderthread.h`、`recorder/ffrecorder.h` 使用。两个类的 `private:` 未标「归实现方」，按 §4 规则仍属冻结面（是否补标注待用户决定，T14 未改该文件） |

### 1.3 §10 迁移

- 来源：`/workspace/claude-run/work/ai-subtitle-research/design-live-v2.md`（151543 字节，md5 `68c1b88b…`，不在任何 git 仓库）
  第 554–892 行「## 10. 模块划分与接口约定」全文，收为本文附录 A（标题降两级，正文逐字相同）。§10 以外的章节仍留在仓库外。
- 仓库内既有引用（头文件注释中的「design-live-v2.md §10.x」）不改：它们指的是附录 A 的对应小节。
- 此后 `work-packages.md` §4「同步 `design-live-v2.md` §10」即指同步本文。

### 1.4 变更规则（沿用 `work-packages.md` §4，不变）

- M0 头文件只追加不修改；追加需双方同意（或用户批准），并在同一变更里同步本文、`ipc-protocol.md`、`work-packages.md`。
- 协议字段追加须配 `tests/asr_host` 协议用例：新字段缺省时与旧消息逐字节一致；旧解码器忽略未知字段 / 未知 type。
- 标「私有成员归实现方，可自由调整」的 `private:` 段不受约束（T14 在 `DegradeController`、`SubtitleMerger` 的这类私有段加了成员）。

### 1.5 OBS 对齐版：P0 用户批准与 A10–A13 追加表（2026-12-19）

依据：仓库外 `SubRec-obs-aligned-design.md` §4、§7。以下 D 编号只指该方案；A10、A11 是本次新条目，
**不是** §0 末尾未采纳的 `SetLevel::stream`、`HostWatchdog::onIntentionalRestart()`。P0 只记录契约，
不改头文件、实现或 legacy 的 protocol 2；分阶段实施与验收见 `work-packages.md` §7.1 起。

| 决策（已批准） | 第一版约定 |
|---|---|
| **D1=A** | 自有 MSVC x64 `/MT` 纯 C ABI 封装 `subrec_asr_engine.dll`；MinGW 主程序同进程动态加载，不直接链接 sherpa/ORT。 |
| **D2=A** | P1–P4 新旧并存，`asr/pipeline=obs\|legacy`，默认 `obs`。批准 `audio_tap.h` **只追加** A10；其余冻结规则不变。PC3 对照后另行书面批准 P5，当前不删旧路径。 |
| **D3=A** | 测试包 `asr/` 暂同时带 `subrec_asr_engine.dll` 和 `subrec-asr.exe`，正式包仍不带 `asr/`；P5 后再移除 exe。 |
| **D4=A** | 保留全部冻结 UI 属性名和调用入口。OBS 路径 `degradeLevel` 只取 0（正常）/4（失败）；丢旧时 `state` 短暂为 `"lagging"`，`degradeReason` 为「识别跟不上，已跳过部分音频」；`restoreLive` 空操作，`refineState` 恒空，保留 `lagSeconds`。 |
| **D5=B** | DLL 支持流式草稿，沿用 G1 模型和 `asr/streamModelId`，默认关闭（仅 SenseVoice + VAD 段定稿）。丢旧初值 `maxLagMs=8000`、`keepMs=2000`，PC3 校准。 |

| # | 头文件 | 追加（签名 / 类型见正文） | 关键决策 | 缺省 / 默认值 | 提供方 → 使用方 | 下游 |
|---|---|---|---|---|---|---|
| A10 | `subtitle/tap/audio_tap.h` | `backlogSamples()`、`dropOldest()`、`Stats` 两字段（§14） | 只追加消费者 API | 计数 0 | `AudioTap` → `LiveAsrWorker` | P1 |
| A11 | `subtitle/runtime/asr_backend.h`、`asr_engine_library.h` | `IAsrBackend`、结果、工厂、加载器与四个扩展点对照（§15） | 执行与隔离由工厂选择 | `InProcessDllBackend` | runtime → worker / session | P1–P3 |
| A12 | `tools/asr_host/capi/subrec_asr_capi.h` | C ABI、结构布局、状态码与导出符号（§16） | 谁分配谁释放，异常不出 DLL | ABI 版本 `1u` | DLL → `InProcessDllBackend` | P2、P4 |
| A13 | `subtitle/runtime/`、`subtitle/service/subtitle_session.h` | `LiveAsrWorker`、落盘、终稿、时间轴、`SubtitleSession`（含 `diagnostics()`、`isStopped()`、`shutdown(bool timedOut)`，§17） | 先归档再丢旧，硬边界不跨句 | 不落盘、不补跑、启用暂停映射 | worker → session → service | P1、P3 |

### 1.6 模块拆分（2026-12-29）

用户批准（原话）：「第 1～4 步（文字处理链、拆引擎、管线接口、旧代码集中存放），同意新增和移动头文件」。
只搬代码，不改字幕效果；既有头文件的签名、字段和语义都不变。各步内容见 §18。

## 2. 兼容性约定与验证

| 约定 | 实现 | 测试（ctest 名） |
|---|---|---|
| 新字段缺省时编码与旧消息逐字节一致 | `features` 空、`streamLoadMs` nullopt、`streamFallbackReason` 空、`request.stream` nullopt、`fault` 空时一律不编码；新字段一律追加在对象末尾 | `proto_stream_default_fields_byte_identical`（硬编码 89902bd 生成的期望字节）、`proto_stream_all_old_messages_byte_identical`（22 种既有消息经旧实现解码再编码逐字节相同） |
| 旧解码器忽略新字段 | 旧实现本来就忽略未知键 | `proto_stream_legacy_decoder_ignores_new_fields`（旧实现解码新宿主的 `hello`/`loaded`、新主进程的 `load`） |
| 旧解码器忽略新 type | 旧实现对 `stream` 返回 `NotSupported`，`AsrHostClient` 记日志后忽略 | `proto_stream_legacy_decoder_ignores_stream_type` |
| 新解码器忽略未知字段、旧消息取缺省 | 新字段先按键查找，键缺失时不触碰 `Status` | `proto_stream_new_decoder_ignores_unknown_fields` |
| 必需字段 / 类型错误 → `HostProtocolError` | 同既有规则 | `proto_stream_decode_errors` |
| `Message` 既有备选顺序不变 | `StreamMsg` 追加在末尾（index 22） | `proto_stream_all_old_messages_byte_identical` |
| `DegradeController` 在 `streamLagSec` 缺省时与旧实现逐 tick 一致（两个入口） | streamLag 条件无值时恒为假 | `subtitle_w_stream_lag_absent_matches_legacy` |

「旧实现」= `tests/asr_host/legacy/asr_protocol_89902bd.*`、`tests/subtitle_live/legacy/degrade_controller_89902bd.*`：
89902bd 原文，仅改命名空间，作测试夹具，不得修改、不得被产品代码引用。

## 3. A4：`StreamRequest`、`StreamUpdate`、`EngineRequest::stream`（`subtitle/subtitle_types.h`）

```cpp
namespace subtitle {
// 先于 EngineRequest 定义（std::optional 需要完整类型）
struct StreamRequest {
    std::string engineId;                   // "sherpa-onnx" | "fake"
    std::string modelId;
    std::filesystem::path modelDir;
    std::string kind;                       // "zipformer2-ctc" | "transducer" | "paraformer"
    int threads = 1;
    struct Endpoint {                       // sherpa-onnx OnlineRecognizer 端点规则（毫秒）
        int rule1SilenceMs = 2400;          // 尚无文字时的尾随静音
        int rule2SilenceMs = 500;           // 已有文字后的尾随静音；初值 max(500, LiveConfig::endpointSilenceMs)
        int rule3MaxMs = 10000;             // 单句最长；初值 LiveConfig::maxSegmentMs
    };
    Endpoint endpoint;
};
struct EngineRequest {
    /* 既有 8 个字段不变 */
    std::optional<StreamRequest> stream;    // 缺省 = 不启用流式通道
};
struct StreamUpdate {                       // proto::StreamMsg::seg；AsrHostClient::streamReady 的载荷
    JobId job = 0;
    int64_t utt = 0;
    int64_t begin16k = 0, upto16k = 0;      // 本句起点 / 已识别到的位置（半开）
    std::string text;                       // UTF-8，本句累计全文
    std::vector<Word> tokens;               // 绝对毫秒；引擎不给时间戳时为空（prob 不传，= -1）
    bool endpoint = false;                  // 本句结束；下一条 utt + 1
    float decodeMs = 0.f;                   // 流式解码耗时（诊断用，不进 RTF）
    std::string fault;                      // 非空 = 流式线程进程内失败（只发一次）
};
}
```

约定：
- `StreamRequest` 的结构体默认值只是兜底；`ModelManager::engineRequestFor`（E，T21）与 QSettings 读取处（`asr/streamModelId`、
  `asr/streamEndpointSilenceMs`）负责填写实际值（O15 §5.6 d-14）。`kind` 不在协议层校验，宿主不认识 → `loaded.streamFallbackReason`。
- 主进程只在 `AsrHostClient::hostFeatures()` 含 `"stream"`、本 Job 未置 `streamDisabled`、语言为 `zh`、流式模型可用（许可已接受、未 stale）
  时才设置 `EngineRequest::stream`；否则保持 nullopt（基线）。这些判断归 D / E（T19、T21），T14 未实现。
- `StreamUpdate` 不进入 runner 的 `segmentIds`（不占 SegId），不进 SRT。`utt` 只在同一宿主进程内有意义；
  主进程以自己维护的进程代数 `hostGen`（T19，runner 私有）+ `utt` 区分，旧进程残留的 `stream` 丢弃。
- `StreamUpdate` 已登记元类型（X2），可走 Queued 连接；`AsrHostClient` 与 runner 同线程，现为直连。

## 4. A1–A3：协议（`subtitle/host/asr_protocol.h`，protocol 仍为 2）

```cpp
namespace subtitle::proto {
struct Hello  { /* 既有 6 个成员不变 */ std::vector<std::string> features; };            // A1
struct Loaded { std::string backend; int64_t loadMs = 0; std::string fallbackReason;     // 既有
                std::optional<int64_t> streamLoadMs; std::string streamFallbackReason; }; // A2
struct StreamMsg { StreamUpdate seg; };                                                   // A3
using Message = std::variant</* 既有 22 个备选，顺序不变 */ ..., Log, StreamMsg>;
}
```

| 消息 | 方向 | 新字段 | 编码规则 | 解码规则 |
|---|---|---|---|---|
| `hello` | 子→主 | `features`: string[] | 非空才编码，追加在末尾 | 可选；非数组或元素非字符串 → 703 |
| `load.request` | 主→子 | `stream`: object（见下） | `request.stream` 有值才编码，追加在 `initialPrompt` 之后 | 可选；非对象 → 703；`stream.engineId` 必需，其余缺省取默认值，未知键忽略 |
| `loaded` | 子→主 | `streamLoadMs`: int；`streamFallbackReason`: string | 分别在有值 / 非空时编码 | 均可选；类型错误 → 703 |
| `stream` | 子→主 | 新 type | 见 `ipc-protocol.md` §4.1；`tokens` 总是编码（可为 `[]`），`fault` 非空才编码 | 必需 `jobId`、`utt`、`b16k`、`upto16k`；`role=refine` 不接受 |

示例（由当前编码器生成，逐字节）：

```
{"type":"hello","protocol":2,"version":"1.0.0","backends":["cpu"],"features":["stream"]}
{"type":"load","request":{"engineId":"sherpa-onnx","modelId":"sense-voice","language":"zh","threads":1,"backend":"auto","vad":{"threshold":0.5,"minSpeechMs":250,"minSilenceMs":500,"speechPadMs":150,"maxSegmentMs":15000},"initialPrompt":"","stream":{"engineId":"sherpa-onnx","modelId":"streaming-zipformer-ctc-zh-int8","modelDir":"C:/Models/stream-ctc","kind":"zipformer2-ctc","threads":1,"endpoint":{"rule1SilenceMs":2400,"rule2SilenceMs":500,"rule3MaxMs":10000}}},"live":{"partialIntervalMs":1000,"maxSegmentMs":10000,"endpointSilenceMs":500,"appendThrottleMs":200,"partFlushIntervalMs":10000,"threadsWhileRecording":1,"agreementN":2,"confirmGuardMs":300,"writeConfirmedToPart":false,"provisionalMinSegmentMs":3000,"revisableCues":2}}
{"type":"loaded","backend":"cpu","loadMs":2300,"streamLoadMs":850}
{"type":"loaded","backend":"cpu","loadMs":2300,"streamFallbackReason":"load"}
{"type":"stream","jobId":7,"utt":0,"b16k":32000,"upto16k":48000,"text":"今天","tokens":[{"t":"今","b":2010,"e":2200},{"t":"天","b":2200,"e":2400}],"endpoint":false,"decodeMs":3.5}
{"type":"stream","jobId":7,"utt":0,"b16k":32000,"upto16k":64000,"text":"今天天气","tokens":[],"endpoint":true,"decodeMs":4}
{"type":"stream","jobId":7,"utt":1,"b16k":64000,"upto16k":64000,"text":"","tokens":[],"endpoint":false,"decodeMs":0,"fault":"engine exception"}
```

`loaded` 新字段的三态（T16 产出、T19 消费）：

| `load` 带 `stream`？ | 宿主结果 | `loaded` | 主进程处理 |
|---|---|---|---|
| 否 | — | 两者缺省 | 基线（F1–F5） |
| 是 | 加载成功 | `streamLoadMs` 有值（可为 0），`streamFallbackReason` 空 | 流式启用 |
| 是 | 加载失败或不支持（未知 `kind`、模型缺失等） | `streamLoadMs` 缺省，`streamFallbackReason` 非空 | 置 `streamDisabled`，基线（F6） |
| 是，但宿主是旧版 | 旧宿主忽略 `stream` | 两者缺省 | 不应发生：主进程只对 `features` 含 `"stream"` 的宿主带 `stream`；若发生，按基线处理 |

`streamFallbackReason` 宿主侧已由 T16 定稿（2026-12-11），只使用下列五个英文短标识。先检查 `kind`，再创建引擎、加载模型；多项同时不满足时按此顺序返回。定稿引擎加载成功后，任何流式回退都仍回 `loaded`，不回整个 Job 的 `error`。

| 值 | 触发条件 |
|---|---|
| `kind` | `kind` 不是 `zipformer2-ctc` / `transducer` / `paraformer`（包括空字符串） |
| `engine` | 未知 `engineId`；构建未包含请求的后端；fake 未启用 `SUBREC_ASR_TEST_HOOKS=1`；工厂/加载返回 EngineUnknown、NotSupported、EngineRuntimeMissing 或 EngineSymbolMissing |
| `missing` | 加载返回 ModelNotInstalled / ModelInstalledStale，如 sherpa 的目录、tokens.txt 或模型组件缺失 |
| `oom` | 可捕获的 `std::bad_alloc`，或加载返回 OutOfMemory / GpuOutOfMemory；进程级 OOM 退出仍由主进程处理 |
| `load` | 其余配置、工厂或加载错误/异常（如端点参数非法、模型歧义/损坏、识别器创建失败） |

主进程侧的诊断原因（A9）另有 `license`、`stale`、`fault`、`kill`（见 §9），由 T19 衔接。

T16 宿主实现补充：

- 本宿主 hello 始终声明 `features:["stream"]`，这是无 stream 请求时相对旧宿主的唯一协议字段差异。未请求流式时 loaded 两个新字段均不出现，也不创建流式线程。
- `open.live=true` 且流式 load 成功时确定 `streamActive`。独立工作线程以 ≤20 ms 的可唤醒等待驱动 `StreamChannel`，独立 spool reader；ORT 固定一个线程。起点 `max(resumeFrom16k, committed−32000)`，积压超过 48000 样本跳到 `committed−8000`。
- `streamActive` 时 SSM partial 始终为 0；另存最近的 `partialIntervalMs`，正值开启流式，0 或 pause 暂停。已有文本先发 endpoint，再停止流式事件；恢复时新开一句。finishing 收尾，已暂停通道不追赶暂停期间音频。
- 流式故障只发一次 `fault`（`engine` / `reader` / `oom`），随后 streamActive=false，SSM 恢复最近间隔；同一次 load 内再次 open 也不复活故障通道。显式新 load 可重新准备引擎；Job 级禁止重启由 T19 的 streamDisabled 保证。
- 流式不发 busy，不参与定稿 progress/RTF；定稿 done 仍只表示 final 已全部发完，不等待卡住的流式推理。quit / EOF / cancel / 替换 open 或 load 均取消并 join 流式线程；再次 open 会重载已取消的流式引擎。fake 挂起可由 requestCancel 解除；真实 ORT 单次调用不可抢占，永久卡住需 T19 按原设计终止宿主。
- 测试钩子复用 `--fake` / `load.fakeOptions`（后者非空时覆盖前者）。带 stream 时宿主把 `stream*` 键交给流式 fake，其余键留给既有 fake；无 stream 时沿用原解析。仅 hooks=1 的 fake 工厂接受注入，真实后端忽略 fake 选项。新增 `streamThrow=N` 在第 N 句（从 0 起）抛进程内异常；`streamLoadFail=CODE` 模拟加载返回错误码，105 抛 bad_alloc；其余 streamRtf/streamCrashAt/streamHang/streamRevise 保持 T15 语义。
- 进程级基线测试使用固定 625eb7e 的宿主运行时对比。每条原始输出经旧协议编解码器核验，hello 只允许 features 差异；跨进程业务序列只归一化 loadMs/decodeMs，hb 与诊断日志的时钟/RSS/调度不参与序列比较。

`setLevel` 不追加字段；`partialIntervalMs` 在宿主 `streamActive` 时兼作流式开关（O15 §4.2 d-1，宿主内部语义，T16 实现）。

## 5. A5：`LoadSample::streamLagSec`（`subtitle/subtitle_types.h`）

```cpp
struct LoadSample { /* 既有 6 个字段不变 */ std::optional<double> streamLagSec; };
```

- 定义：`(committed16k − 最近一次 stream.upto16k) / 16000`，单位秒。
- **有值的条件**（全部成立，O15 §5.2 d-4）：本 Job 未置 `streamDisabled`；宿主 `features` 含 `stream` 且 `loaded` 未带
  `streamFallbackReason`；当前级别 L0；未暂停；不在 finishing；宿主已 `open`。任一不成立 → `nullopt`（不是 0，不累加）。
- 起点与宽限：每次 `open`（含重启 / 重载）、`resume`、L1→L0 恢复时，「最近一次 upto16k」重置为 `max(当前值, committed − 2 s)`，
  并有 3 s 宽限期（暂定），宽限期内给 `nullopt`。只接受当前 `hostGen` 的 `stream`。
- 填写方：runner（T19）。T14 的 runner 从不填写，所以生产路径上始终是 `nullopt`，降级行为与基线完全相同。
- T19 实现（`subtitle_job_runner.cpp` `tick()`）：有值条件 = 宿主 `loaded` 后 `streamActive`（请求了 stream 且无
  `streamFallbackReason`）且本 Job 未置 `streamDisabled`、L0、未暂停、非 finishing、`opened`、已过宽限期；值为
  `max(0, committed − streamUpto) / 16000`，`streamUpto` 是当前 `hostGen` 已接受的 `stream.upto16k` 最大值。起点在 `loaded`
  （每次 open）、暂停后恢复（`notifyCommitted` 使 `paused` 变 false）、L1→L0 时重置为 `max(streamUpto, committed − 32000)`，
  宽限期 `testDuration(3000)` ms。新 Job 激活时 `streamUpto` 清零。
- 宿主侧积压上界与主进程可见延迟的关系（T22 实测，报告 T22-05）：宿主在每步读取前若积压 > 3 s 就跳到 `committed − 0.5 s`，
  但一步会读完全部积压并阻塞解码、期间不发保活，所以主进程看到的 `streamLagSec` 峰值约为「积压 × (1 + 流式 RTF)」。
  fake `streamRtf` 1.0 / 1.5 / 2.5 时峰值分别约 0.3 / 6.7 / 10.4 s；后者会越过 F8 的 10 s 卡死线。

## 6. A6：`DegradeThresholds` 流式阈值与 `DegradeController` 约束（`subtitle/live/degrade_controller.h`）

```cpp
struct DegradeThresholds {
    /* 既有阈值名称与数值不变 */
    double l0l1StreamLagSec = 3.0;  int l0l1StreamLagHoldMs = 10000;   // DegradeController 读取
    int streamProbationMs = 30000;          // 第 1 次 streamLag 降级恢复 L0 后的观察期（Runner 读取）
    int streamRecoverHoldMs = 120000;       // 第 1 次 streamLag 降级后 L1→L0 需持续的时长（Runner 读取）
};
```

`DegradeController` 的 streamLag 规则（T14 已实现于 `degrade_controller.cpp` 的 `tickImpl`）：

1. **两个入口一致**：`tick(const LoadSample &)` 与 `tick(const LoadSample &, const RecordingHealthDecision &)` 都经 `tickImpl`，
   streamLag 逻辑只此一处（1aef1cd 之后生产路径走带 decision 的重载，写在别处会被绕过）。
2. **只在 L0 生效**：`streamLagSec` 有值且 `> l0l1StreamLagSec` 持续 `l0l1StreamLagHoldMs` → L1，reason `"streamLag"`。
   L1 / L2 下忽略（不升 L2，也不阻止或延长既有的 L1→L0 恢复——那是 runner 的职责，见第 5 条）。
3. **无值不计时**：`nullopt` 或 `≤` 阈值都会清零该计时（与既有 `sustained` 语义一致：条件中断即重来）；值恢复后从头计。
4. **优先级**：同一 tick 中既有原因（`lag` / `rtf` / `sysCpu`）先判，`streamLag` 最后；rec → L3、L2 下 `lagL2` → L3 仍最先。
   遵守 10 s 最小迁移间隔；任何迁移（含 `forceLevel`）都清零 streamLag 计时。
5. **缺省时完全不变**：`streamLagSec` 恒为 `nullopt`（或从不超过阈值）时，两个入口的每次输出、`level()`、`reason()` 与 89902bd
   逐 tick 相同（`subtitle_w_stream_lag_absent_matches_legacy`，5 个随机种子 × 2 种模式 × 2 个入口 × 12000 tick）。
6. **runner 侧（T20，O15 §5.4 d-3）**：`streamLagDegrades` 计数（只计 reason 为 `streamLag` 的进入 L1）；第 1 次后 L1→L0 需额外
   持续 `streamRecoverHoldMs`，恢复后 `streamProbationMs` 观察期内 streamLag `> 3 s` 持续 5 s（暂定，**该 5 s 没有对应阈值字段**，
   T20 若要可调需另提 M0 追加或用 `.cpp` 常量）即回 L1 并计第 2 次；≥ 2 次停在 L1。阻止 / 延长恢复用既有 `forceLevel`
   或「不把恢复结果交给 `level()`」实现，`DegradeController` 不读 `streamProbationMs` / `streamRecoverHoldMs`。
   **T20 实际实现（按管家指示，取代上一句的分工）**：迟滞全部在 `degrade_controller.cpp` 内完成。头文件 private 段不能加成员，
   计数与观察期起点放在 `.cpp` 匿名命名空间里以对象地址为键、带互斥锁的侧表（构造时清零，防地址复用）。规则：
   - 只有 reason 为 `streamLag` 的进入 L1 才计数；计数 = 0 时行为与 T14 完全相同；
   - 计数 = 1：L1→L0 需持续 `max(l1l0HoldMs, streamRecoverHoldMs)`（基线条件 lag < 3、rtf < 0.3、sysCpu < 75 仍须满足）；
     恢复到 L0 时开始 `streamProbationMs` 观察期，期内 streamLag 持续时长改用 `.cpp` 常量 `kStreamProbationHoldMs = 5000`；
   - 计数 ≥ 2：本 Job 不再 L1→L0（L1↔L2 照常）；
   - `forceLevel` 保留计数（Job 级），清除观察期起点。**T22 修正**：runner 的 `level()` 在每次 `tick()` 迁移后都会用同一 level、
     reason 再调一次 `forceLevel`；T20 原实现因此在生产路径上立即清掉观察期，5 s 规则从未生效。现在「与当前 level、reason 相同且
     发生在最近一次迁移的同一采样时刻」的 `forceLevel` 视为回显，不清观察期（用例 `subtitle_w_stream_hysteresis_runner_echo_keeps_probation`）；
   - 侧表没有析构清理（头文件无析构函数可加）；对象被复制时副本不带迟滞状态。runner 中每个 Job 只有一个 `DegradeController`，不复制。
   - `thresholds()`（runner）在 `SUBREC_TEST_ASR_TIME_SCALE` 下只缩放既有阈值，不缩放 A6 的三个流式时长，`kStreamProbationHoldMs`
     也不缩放，所以迟滞规则只能在 `DegradeController` 单测里验证，runner 级用例无法在秒级内覆盖。
7. reason 新增短标识 `streamLag`。头注释说「中文文案由 SubtitleService 映射」，但 89902bd 代码中未见映射表
   （`degradeReason` 原样透出到 UI 提示）；若界面需要 `streamLag` 的文案，由 F / D 补。

单测：`subtitle_w_stream_lag_{absent_matches_legacy, threshold_hold, no_value_resets, priority, min_interval, l0_only,
rec_precedes, entries_equivalent}`，除 `entries_equivalent` 外每例都分别经两个入口运行。

## 7. A7：`AsrHostClient`（`subtitle/host/asr_host_client.h`）

```cpp
class AsrHostClient : public QObject {
public:
    QStringList hostFeatures() const;              // 最近一次 hello 回复的 features
signals:
    void streamReady(subtitle::StreamUpdate);      // 子进程 stream 消息；fault 非空 = 流式线程失败（只发一次）
};
```

- `hostFeatures()`：收到 hello 后、发出 `ready` **之前**填好，所以 runner 在 `ready` 回调里读到的是本进程的值；每次 `start()` 清空；
  进程退出后保留到下一次 `start()`。旧宿主（无 `features`）→ 空列表。存储在 `.cpp` 的 `ClientState`。
- `streamReady`：每条成功解码的 `stream` 消息发一次，`fault` 原样在 `StreamUpdate::fault` 里；hello 之前收到 → 与其他消息一样按
  `HostProtocolError` 处理。客户端不过滤 `jobId`、不维护进程代数（由 runner 做）。`stream` 计入 `[SubDiag:client] summary`
  的 `rx.stream` 计数，不逐条打日志（与 `partial` 同为高频类型）。
- 线程：与既有信号相同（runner 线程，直连）。
- 单测：`subtitle_d_host_stream_ready`、`subtitle_d_host_features_old_host`（fake 宿主脚本回放）。

## 8. A8：`SubtitleMerger::onStream` / `streamRevisions()`（`subtitle/live/subtitle_merger.h`）

```cpp
void onStream(const StreamUpdate &);   // 不经过 LocalAgreement
uint64_t streamRevisions() const;      // 本 Job 内流式句被非前缀改写的次数
```

T14 桩（历史行为，已由 T17 替换，`subtitle_merger.cpp`）：
- 只记录最近一条更新（私有 `m_stream`），**不改 `current()`、不碰 `SubtitleDocument`**；`fault` 非空的更新忽略。
- 修订计数：同一 `job` 同一 `utt`，新 `text` 不以旧 `text` 为前缀（改写或变短）→ `+1`；相同文本（保活）或前缀扩展不计；
  新 `utt` 不计。`onHostRestarted()`（`onSplice()` 经它）清空记录，因为新进程的 `utt` 从 0 重来。
- 单测：`subtitle_h_stream_revisions`、`subtitle_h_stream_display_unchanged`。

T17 必须实现的显示规则（O15 §5.5，签名不变）：
1. 实色 / 浅色：`tokens` 中 `endMs ≤ upto16k / 16 − confirmGuardMs` 的部分实色，其余浅色；无 tokens 时只把最后 1 个字作浅色。
2. 句内只追加；违反时直接用新文本替换并计 `streamRevisions`（计数口径与桩一致，可沿用）。
3. 句尾：`endpoint = true` 后保留该句显示，直到下一句 `utt` 有文字，或与它时间重叠的 final 到达；final 接管后显示 3 s（R2 的 `m_displayUntilMs`）。
4. `onStream` 写 `m_display` 时 `ConfirmedPrefix.id = -1`（哨兵）；`onFinal` 分两支：显示来自 SenseVoice（id ≥ 0）→ 原 R2 规则；
   来自流式 → 仅当 final 区间与流式句区间重叠且该句已 `endpoint` 或被更新 `utt` 取代前才接管；下一句已有文字时旧 final 不抢回。
5. `onSplice` / `onHostRestarted` / `onLevelChanged(L1 及以上)` 清空流式显示（既有方法「清除当前句显示」语义的扩展，签名不变）。
6. 流式模式下 `LocalAgreement` 与 `writeConfirmedToPart` 不参与。R2 既有用例 `subtitle_h_display_*` 必须仍通过；
   新增「流式句 + 重叠 final 替换」「下一句已开始时旧 final 不抢回」「不重叠的 final 不抢流式显示」三例。

T17 已实现以上规则：tokens 必须完整、逐字节对应 text，token 边界须为 UTF-8 码点边界，时间戳须合法且结束时间不递减；否则与无 tokens 一样退化为仅最后一个码点浅色，保留原文、不处理标点，退化路径不伪造 `confirmed` / `confirmedUpto16k`。显示句身份与区间独立于最近保活保存，下一 utt 空文本不挤走上一句；final 只按同 Job 的非空半开区间重叠接管当前显示句（包括尚未 endpoint 的活动句），接管后同 utt 的迟到草稿不再显示。L1+ 忽略流式显示更新，修订统计仍沿用 T14 口径。原 `display_unchanged` 函数及断言以 `t14_display_unchanged_superseded` 保留、不再登记，由 `subtitle_h_stream_display_updates` 验证新行为；`subtitle_h_stream_revisions` 断言不变。

T19 测试衔接：`tests/subtitle_service/service_tests.cpp` 的 `stream_stub_forwarding` 仍含 T14「不改变显示」断言 `f.splits.size() == 0`；T17 后脚本中两条有效流式文本会产生 2 次显示更新，该断言失败。T17 修改范围不含该目录，保留原测试，待 T19 按新的流式显示行为更新；`streamRevisions == 1` 的诊断断言仍通过，T18 可沿用计数口径。

T18 衔接已完成：仅将上述显示断言更新为 2 次，并核对合并后的文本依次为 `today`、`to day`；其余断言保持不变。

## 9. A9：诊断字段（`subtitle/service/subtitle_diagnostics.h`）

```cpp
struct RunnerProgressDiagnostics {          // 纯 std::atomic 镜像，任何线程可无锁读取
    std::atomic<uint64_t> job{0};  std::atomic<int64_t> lastProgressUtcMs{0};   // 既有
    std::atomic<uint64_t> streamN{0};           // runner 接受的 stream 消息数（当前 Job）
    std::atomic<double>   streamLagMaxSec{0};   // streamLagSec 有值期间的最大值
    std::atomic<uint64_t> streamRevisions{0};   // SubtitleMerger::streamRevisions() 的镜像
    std::atomic<uint64_t> streamKills{0};       // 为关流式而主动重启宿主的次数（每 Job ≤ 1）
};
struct ServiceDiagnostics {                 // GUI 线程的普通值快照（serviceDiagnostics()）
    int64_t committed16k, written16k, sampledUtcMs, lastProgressUtcMs;          // 既有
    uint64_t streamN = 0; double streamLagMaxSec = 0; uint64_t streamRevisions = 0; uint64_t streamKills = 0;
    std::string streamFallbackReason;           // 空 = 无回退
};
```

| 字段 | 生产者 | T14 现状 | 待实现 |
|---|---|---|---|
| `streamN` | runner `streamReady` 回调（当前 Job 的消息） | 已计数 | T19 加 `hostGen` 过滤后保持同一口径 |
| `streamRevisions` | runner 在每次 `onStream` 后镜像 merger 计数 | 已镜像 | — |
| `streamLagMaxSec` | runner 计算 `streamLagSec` 时取最大 | 恒 0 | T19 |
| `streamKills` | runner 流式卡死重启（F8） | 恒 0 | T19 |
| `streamFallbackReason` | GUI 侧（F4 `license`、F5 `stale`）与 runner 侧（F6 `loaded.streamFallbackReason` 原值、F7 `fault`、F8 `kill`、F10 `oom`） | 无生产者，恒空 | T19 / T21：字符串跨线程时经 queued 信号或 service 状态对象传到 GUI 线程，**不得**放进 `RunnerProgressDiagnostics` |

T19 / T21 落地后的实际状态（T22 核对）：四个数值均已有生产者（`streamN` 只计当前 `hostGen`、当前 Job、未禁用时接受的非 fault
消息；`streamLagMaxSec` 在 `tick()` 中对有值的 `streamLagSec` 取最大；`streamKills` 在 F8 时 +1）。`streamFallbackReason`
不进原子镜像：runner 写入 `RunnerState` 内带互斥锁的 `JobId → reason` 表（每 Job 只记第一个原因），服务侧另有
`serviceStreamReason`；`serviceDiagnostics()` 先取服务侧原因，再经 `.cpp` 内函数 `subtitle::detail::runnerStreamFallbackReason()`
读 runner 表（`shutdown()` 前先拷到服务侧）。宿主 `loaded` 的新字段经 `AsrHostClient` 的动态属性 `subrecStreamFallbackReason` /
`subrecStreamLoadMs` 交给 runner（`loaded` 信号签名冻结）。

| 取值 | 生产者 | 触发 | O15 场景 |
|---|---|---|---|
| `missing` | 服务（`beginRecording`） | `asr/streamModelId` 非空，但 `engineRequestFor(streamId)` 返回空：未下载、**许可未接受**、校验失败或 stale 都记这一个值 | F4、F5（O15 原定 `license` / `stale`，T21 合并为 `missing`，见 T22 报告 T22-02） |
| `stale` | 服务 | 预填在请求里的 `stream` 二次校验失败（生产路径不预填，实际只在测试中出现） | F5 |
| `features` | runner（`ready`） | 宿主 `hello.features` 不含 `stream` | F3 |
| `language` | runner（`ready`） | 请求语言不是 `zh`（服务对非 zh 本来就不附 `stream`，生产路径一般不出现） | F2 |
| `kind` / `engine` / `missing` / `oom` / `load` | 宿主 `loaded.streamFallbackReason` 原值（runner 置 `streamDisabled`） | 见 §4 | F6 |
| `fault` | runner（`streamReady`） | `stream.fault` 非空（宿主的 `engine` / `reader` / `oom` 细分只进日志） | F7 |
| `kill` | runner（`tick()`） | `streamLagSec > 10 s` 且看门狗正常：经 `launch()` 重启，不计预算，每 Job 至多 1 次 | F8、F12 |
| `oom` | runner（`exited`） | 流式启用时宿主以 137 退出（L1/L3 迁移仍按基线） | F10 |
| `crash` | runner（`exited`） | 流式启用时宿主其他异常退出 / 看门狗终止（计入重启预算，同基线） | F9 |

- 四个数值在 runner 激活新 Job 时（`next()`）清零；`serviceDiagnostics()` 只在 `RunnerProgressDiagnostics::job` 等于当前 Job 时
  拷贝它们（与既有 `lastProgressUtcMs` 同一条件）。
- AutoTest（T18）从 `serviceDiagnostics()` 读取并输出 `streamN`、`streamLagMaxSec`（v3 写作 streamLagMax，以本字段名为准）、
  `streamRevisions`、`streamFallbackReason`、`streamKills`。
- 单测：`subtitle_d_service_stream_stub_forwarding`（runner 计数 / 镜像）。

T18 已实现（`capture/autotest_stream_diag.h`、`autotest_subtitle.h`）：`record_seconds_subtitle_live` 在 done/timeout 等收尾路径只读采样，追加固定字段日志；`streamLagMax` 的值取 `streamLagMaxSec`，单位秒，回退原因用 JSON 字符串转义，空串表示无回退。既有 `[SubDiag:autotest]` 字段、PASS/FAIL、退出码、30 s 收尾超时及新旧 UI 选择不变。

```text
[SubDiag:stream] streamN=12 streamLagMax=0.25 streamRevisions=1 streamFallbackReason="" streamKills=0
[SubDiag:streamUtt] {"clip":"autotest","category":"zh","utt":1,"begin_ms":250,"end_ms":1800,"disp":"今天我们看设置","final":"今天我们来看设置"}
```

- 逐句记录 `currentLineChanged` / `currentLine`：相同文本和前缀扩展延续；非前缀替换（含缩短）结束旧句并开新句；清空只结束旧句，下次非空另开句。`utt` 从 1 递增，`disp` 保留结束前最后一次非空文本，收尾关闭未结束句。
- 时间为 GUI 首次观察到录制 `Running` 后的单调毫秒，收尾不重置；`begin_ms` 是首次非空显示时刻，`end_ms` 是清空、替换或收尾时刻，区间为 `[begin_ms,end_ms)`。优先由录制状态通知建立零点，现有 100 ms 轮询兜底；调度延迟会带来零点误差。它是**显示观察句**，不是 host utt：公开属性不暴露 endpoint/音频句时间，非前缀修订和 final 上屏替换也会切句，无法精确还原 endpoint 前草稿。
- 最终 SRT 的成片毫秒直接对齐上述录制毫秒（偏移 0，不猜测/扣除推理延迟）；把严格重叠、非空、正长度的 cues 按起始时间排序，以单个空格拼成 `final`。仅边界相接、零长度显示区间、不重叠或尚未 done 时为 `null`；日志额外标 `final_note="no_overlapping_final_srt_cue"`。这是尽力匹配，显示滞后可能导致漏配或跨音频句匹配，应结合人工 `ref` 审核。
- 可选 `SUBREC_AUTOTEST_STREAM_JSONL=<path>` 在收尾写 UTF-8 JSONL，每行仅含上述 7 个字段，不混入 summary。未设置/空路径不写文件；`SUBREC_AUTOTEST_CLIP` 缺省/空白为 `autotest`，`SUBREC_AUTOTEST_CATEGORY` 缺省/非法为 `zh`（支持 `zh/mix/en`）。写失败只记 `[SubDiag:streamExport]`，不改变判定。
- 转换脚本零依赖，接受上述日志或 JSONL，5 项诊断写 stderr、评测数据写 stdout 或 `-o`。无 `final` 的行必须用 `--ref-file` 补参照，否则明确报错（cer_eval 不接受 final/ref 同时为 null），不静默丢句。参照文件是 `{"clip":"autotest","utt":1,"ref":"校对稿"}` 形式的 JSONL，按覆盖后的 clip/utt 匹配。

```sh
python3 tools/subtitle_eval/autotest_stream_to_cer.py tests/autotest_ui/samples/stream_log.txt -o /tmp/stream-cer.jsonl
# 实录可用 --clip zh01 --category zh --ref-file /tmp/ref.jsonl；JSONL 输入也走同一入口。
python3 /path/to/cer_eval.py /tmp/stream-cer.jsonl --json /tmp/stream-report.json --csv /tmp/stream-report.csv
```

单测：`autotest_stream_{metrics,splitting,time_boundaries,final_matching,json_and_log,environment_and_ui,optional_export,to_cer}`（ci），以及既有 `autotest_ui_selection`。

## 10. T14 在 runner 中的桩接线（`subtitle_job_runner.cpp`，T19 替换）

```
AsrHostClient::streamReady(u)
  └─ 非当前 Job → 丢弃
     fault 非空 → 记一行 [SubDiag:stream] fault（不置 streamDisabled）
     streamN += 1 → merger.onStream(u) → 镜像 streamRevisions → display(j)（桩不改显示，故无变化）
```

T14 **没有**做的（属 T19）：`ready` 里按 `hostFeatures()` 决定是否带 `request.stream`；`hostGen`；`streamDisabled`（Job 级，跨重启保留）；
`streamLagSec` 计算与 `LoadSample` 填写；fault / `streamFallbackReason` / OOM / 崩溃时置 `streamDisabled`；流式卡死经 `launch()`
重启且不计预算；流式启用时 RTF 只算定稿、回退时清零 `partialDecodeMs`。T14 也没有在 `tools/asr_host/src/` 新建任何流式引擎
（`IStreamEngine` 由 T15 提供）。

T19 已替换上述桩（T22 核对，`subtitle_job_runner.cpp`）：

```
launch()        ++hostGen；streamRequested = streamActive = false；streamReady 回调捕获本次 gen
ready           req.stream 仅在 hostFeatures 含 "stream"、!streamDisabled、live、!finishing、language == "zh" 时保留
                （缺 feature 记 features，非 zh 记 language；其余情况静默去掉）
loaded          请求了 stream：宿主带 streamFallbackReason → streamDisabled + 记原值；否则 streamActive = true
                open 后重置 streamLag 起点与宽限期
streamReady     gen ≠ hostGen → 丢弃（日志只记一次 stale-gen）；非当前 Job / streamDisabled / !streamActive → 丢弃
                fault 非空 → streamDisabled、streamActive = false、记 fault、partialDecodeMs = 0，不转发
                否则 streamN++、streamUpto = max(streamUpto, upto16k)、merger.onStream、镜像 streamRevisions、display
finalReady      streamActive 时 RTF 只算定稿 decodeMs
exited          流式启用中：137 → oom，其余 → crash，都置 streamDisabled；看门狗 / 预算 / L1·L3 逻辑不变
tick()          计算 streamLagSec（§5）；> 10 s 且看门狗本轮正常且本 Job 未杀过 → streamDisabled、kill、streamKills++、launch()
                （不调 onExit、不计预算、不发 hostRestarting）
```

`streamDisabled` / `streamFallbackReason` / `streamKilled` 存在 `Job` 上，跨 `launch()`、`setLiveConfig` 重载、`restoreLive`、
延后重试保留。`detachHost()` 先断开旧宿主的全部信号再 kill，所以旧进程的 `stream` 实际到不了回调；`hostGen` 比较是第二道防线。

## 11. 下游任务对照（v3 WBS）

| 任务 | 包 / 负责 | 使用的追加 | 必须遵守的约定（本文节号） | 验收要点 |
|---|---|---|---|---|
| T16 C2 宿主流式线程 | C / Codex | A1、A2、A3、A4（读 `request.stream`） | hello 带 `features:["stream"]`（§4）；`loaded` 三态（§4）；`stream` 字段、必需项、累计 `text`、1 s 保活、200 ms 节流、`fault` 只发一次（`ipc-protocol.md` §4.1）；`setLevel` 分流（O15 §4.2） | `load` 不带 `stream` 时与基线逐条一致；`proto_stream_*` 不得回归 |
| T17 H `onStream` | H / Codex | A8 | §8 第 1–6 条；签名不变 | R2 用例仍通过 + 3 个共存用例；`subtitle_h_stream_*` 按新行为更新 |
| T18 AutoTest 诊断（已实现） | G / Codex | A9 | §9；只读 `serviceDiagnostics()`；5 项摘要 + 逐句日志/可选 JSONL + 零依赖转换脚本 | 可供 CER_disp 评测；ci 单测覆盖；不影响 `SUBREC_AUTOTEST_UI=new` |
| T19 D runner / client | D / ZCode | A1–A4、A7、A9（生产者） | §3 带 `stream` 的条件；§5 `streamLagSec` 定义域；§7；§9 字符串分离；§10 待办 | `features` 缺失 → 基线；d-5、d-6 用例 |
| T20 W 降级 | W / ZCode | A5、A6 | §6 第 1–6 条（`tickImpl` 已实现 L0→L1，T20 做 runner 侧迟滞） | 振荡用例：10 min 内 L0↔L1 ≤ 2 次，第 2 次后停 L1；`subtitle_w_stream_lag_*` 不得回归 |
| T21 E/F 模型与设置 | E、F / Codex | A4 `StreamRequest` | §3：结构体默认值只是兜底，`engineRequestFor` 填实际值；许可 / stale → 不带 `stream` | 缺文件 / 大小不符 / 许可未接受 → 不带 `stream` |

## 12. 待定事项（不阻塞 T14 合入）

1. `streamFallbackReason` 宿主侧已由 T16 定稿为 `kind` / `engine` / `missing` / `oom` / `load`，取值表与触发条件见 §4；主进程侧诊断原因由 T19 在 §9 衔接。
   **（T22：已落地，完整取值表见 §9。F4/F5 合并记 `missing`，是否恢复 `license` / `stale` 细分待用户决定。）**
2. probation 内「streamLag > 3 s 持续 5 s」没有阈值字段（§6 第 6 条），T20 决定用 `.cpp` 常量还是另提追加。
   **（T22：T20 用 `.cpp` 常量 `kStreamProbationHoldMs = 5000`。）**
3. `recording_health.h` 两个类的 `private:` 是否补「归实现方，可自由调整」标注（T03 §2.7 选项 1 提到，T14 未改，待用户决定）。（T22：仍待定）
4. O15 §6.5 第 2 步「提供方 / 使用方逐项签字」未见记录，以用户批准为准（§1.1）。
5. （T22 新增）`degrade_controller.h` 的头注释与 A6 字段注释写着「streamProbationMs / streamRecoverHoldMs 由 Runner 读取、
   DegradeController 不读」，与 T20 实现相反。冻结头文件，只能等下次 M0 追加时一并改注释（不涉及接口）。

## 13. F1–F17 回退场景与用例对照（T22）

场景定义见 O15 §5.3。「可用 fake 验证」的场景都已有 ctest 用例（标 T22 的是本次补的）；F17 的 PC3 验收部分不可 fake。

| # | 场景 | 用例（ctest 名） |
|---|---|---|
| F1 | 未配置流式模型 | `subtitle_d_service_stream_model_settings`（default-off）；UI `streamSettingsSwitchOptIn`（`subtitle_live_ui_tests`，NEW_UI=ON） |
| F2 | 语言非 zh | `subtitle_d_service_stream_model_settings`（english） |
| F3 | 旧宿主无 `features` | `subtitle_d_service_stream_features_missing_baseline`、`subtitle_d_host_features_old_host` |
| F4 | 许可未接受 | `subtitle_d_service_stream_model_missing`（license-not-accepted）、`stream_license_required`、UI `streamSettingsLicenseGate` |
| F5 | 模型缺失 / stale | `subtitle_d_service_stream_model_missing`（not-downloaded、bad-sha、missing-component、wrong-size）、`subtitle_d_service_stream_d6_stale_provider`、`stream_installed_stale`、`engine_request_missing_or_stale` |
| F6 | 流式模型加载失败 | `host_stream_load_fallback_{kind,engine,missing,load,oom}`、`subtitle_d_service_stream_loaded_fallback_reason`、`subtitle_d_service_stream_loaded_fallback_all_reasons`（T22）、`subtitle_d_service_stream_model_disabled_restart` |
| F7 | 流式线程进程内异常 | `host_stream_f7_fault`、`subtitle_d_service_stream_fault_disables`、`subtitle_h_stream_fault_ignored`、`proto_stream_roundtrip_stream_msg_fault` |
| F8 | 流式卡死（> 10 s，hb 正常） | `subtitle_d_service_stream_d5_stuck_restart`、`host_stream_hang_hb_continues`、`stream_fake_hang` |
| F9 | 流式启用时宿主崩溃 | `subtitle_d_service_stream_f9_crash_disables`（T22）、`host_stream_crash_at`、`stream_fake_crash_at` |
| F10 | OOM（137） | `subtitle_d_service_stream_d6_oom` |
| F11 | 录制中改设置重载 | `subtitle_d_service_stream_d6_reload_keeps_disabled`、`subtitle_d_service_stream_model_disabled_restart` |
| F12 | 杀流式不耗尽预算 | `subtitle_d_service_stream_d5_stuck_restart`（不计预算、每 Job 一次、之后真实崩溃不判毒段） |
| F13 | 其他原因耗尽预算 → L3 | 基线用例（`subtitle_d_service_crash_recovery`、`hang_recovery` 等）；流式专项无（流式启用时第一次崩溃就按 F9 禁用流式，「未禁用的 L3 延后重试带 stream」只在流式从未启用时出现） |
| F14 | L1 及以上 | `subtitle_d_service_stream_lag_no_value_when_paused_or_l1`、`subtitle_h_stream_clear_levels`、`host_stream_d1_setlevel`、`subtitle_w_stream_lag_l0_only` |
| F15 | streamLag 第 2 次降级停 L1 | `subtitle_w_stream_hysteresis_{second_degrade_locks_l1,oscillation_10min,runner_echo_keeps_probation}`（后者 T22） |
| F16 | after / L3 / finishing | `host_stream_live_false_no_thread`、`host_stream_pause_finish_reopen`、`subtitle_d_service_stream_f16_finishing_no_stream`（T22） |
| F17 | 未达门槛保持实验开关 | 默认关：`subtitle_d_service_stream_model_settings`、`streamSettingsSwitchOptIn`；门槛判定属 T24 PC3 验收 |

慢流式模型演练（T13 §6.5 第 4 项）：`host_stream_fake_rtf_sweep`（T22），见 §5 末条。

## 14. A10：`AudioTap` 消费者 API（`subtitle/tap/audio_tap.h`）

OBS 对齐版（设计 §4.1）。在 `AudioTap` 消费者段追加两个方法，在既有 `Stats` **末尾**追加两个字段：

```cpp
int64_t backlogSamples() const noexcept;
int64_t dropOldest(int64_t keepSamples) noexcept;

struct Stats {
    uint64_t pushed = 0, droppedBlocks = 0, droppedSamples = 0, formatRejects = 0, maxPushNs = 0;
    uint64_t splices = 0;
    uint64_t droppedOldestSamples = 0, dropOldestEvents = 0;
};
```

1. 任意线程可调用 `backlogSamples()`，只读原子量、wait-free。按 **48 kHz 样本**计 `push` 已接收但尚未 `release` 的积压，含已 `pop` 未释放的块。
   先读 `released`、再读 `published`；第三方读者两次读取之间生产者和消费者都可能推进，快照上限为环容量。
2. `pop` / `release` / `dropOldest` 必须由同一消费者（legacy `IngestWorker` 或 OBS `LiveAsrWorker`）调用。
   `dropOldest(keepSamples)` 对调用时的积压按**整块**丢弃并 `release`，直到剩余量 **≤ `max(0, keepSamples)`**，不切块；
   非整块对齐时会少留不足一块。持有未 `release` 的块（`held`）时返回 0，不修改队列。返回实际丢弃的 48 kHz 样本数；
   仅实际丢旧时累计 `droppedOldestSamples`、`dropOldestEvents`，并使下一个 `pop` 成功取出的块带 `Block::splice = true`。
3. 为支持上述快照，生产者每个成功接收的块多一次 `published` **release store**，无 RMW、无等待。
   `push` 仍 wait-free、`noexcept`、不加锁、不分配；样本环或描述符环满均丢最新块，原有统计语义不变。
   描述符 `entries` 上限为 4096 块，小帧可能在样本积压达到默认 80% 应急阈值之前就耗尽描述符。
   消费者应急丢旧与归档后的常规 16 kHz 丢旧见 §17.1。

## 15. A11：`IAsrBackend` 与四个预留扩展接口（`subtitle/runtime/`）

设计 §4.2、§4.5–§4.6。`subtitle_runtime` 为纯 C++17、无 Qt；以下运行时签名省略 `namespace subtitle`。
沿用 `#pragma once`、头部职责 / 线程说明与 `m_` 成员前缀。跨模块失败返回 `subtitle::Status`（`success()` / `error(code, msg)`，
用 `ok()` 判断），异常不跨模块。样本号按 `48k` / `16k` 后缀区分，区间一律半开 `[begin, end)`，时间均对齐成片。

| 扩展点 | 第一版 | 调用方 / 预留实现 |
|---|---|---|
| 1. `IAsrBackend`（执行 / 隔离） | `InProcessDllBackend`；测试用 `FakeAsrBackend` | worker 只依赖接口；预留 `ChildProcessBackend`，极简子进程壳加载同一 DLL，配 Job Object 和轻量 watchdog |
| 2. `IAudioArchiveSink`（独立落盘） | `NullAudioArchiveSink` | worker 重采样后旁路 `append`；预留由 `PcmSpool` 改造的 `WavArchiveSink`（§17.2） |
| 3. `IOfflineSubtitleFinalizer`（离线终稿） | `NullOfflineSubtitleFinalizer` | session 写出实时稿后询问；预留 `ArchiveRefineFinalizer` 补缺漏区间或全篇（§17.2） |
| 4. `ITimelineMapper`（暂停 / 恢复） | `PauseTimelineMapper` **第一版即启用** | worker 映射时间并上报硬边界；预留独立时钟的偏移 / 漂移校正（§17.3） |

### 15.1 后端、结果与工厂（`asr_backend.h`）

```cpp
enum class AsrExecutor { InProcess, ChildProcess, Fake };
enum class AsrResultKind { Final, Stream };

struct AsrResult {
    AsrResultKind kind = AsrResultKind::Final;
    int64_t begin16k = 0, end16k = 0;
    std::string text, language, emotion, event;
    std::vector<Word> words;
    int64_t utt = 0;
    bool endpoint = false;
    bool forcedCut = false;
    float decodeMs = 0.f;
};

using BackendConfig = EngineRequest;
using BackendEvent = AsrResult;

struct AsrBackendInfo {
    std::string executor;
    std::string backendUsed;
    std::string engineVersion;
    uint32_t capiVersion = 0;
};

class IAsrBackend {
public:
    virtual ~IAsrBackend() = default;
    virtual Status open(const EngineRequest &, AsrBackendInfo *info) = 0;
    virtual Status accept(const float *pcm16k, size_t n, int64_t first16k) = 0;
    virtual Status markBoundary(int64_t at16k) = 0;
    virtual Status poll(std::vector<AsrResult> &out) = 0;
    virtual Status flush(std::vector<AsrResult> &out) = 0;
    virtual void requestCancel() noexcept = 0;
    virtual void close() noexcept = 0;
};

class AsrBackendFactory {
public:
    virtual ~AsrBackendFactory() = default;
    virtual std::unique_ptr<IAsrBackend> create(AsrExecutor, Status *err) = 0;
};

class DefaultAsrBackendFactory final : public AsrBackendFactory {
public:
    explicit DefaultAsrBackendFactory(std::filesystem::path engineDir);
    std::unique_ptr<IAsrBackend> create(AsrExecutor, Status *err) override;
};
```

- `AsrResult` 字符串为 UTF-8，`words` 用录制时间轴绝对毫秒，`decodeMs` 为解码耗时。`Stream` 的 `utt` 为句序号，
  `end16k` 为已识别到的位置，`endpoint` 表示本句结束；`Final` 的 `forcedCut` 表示硬边界 / 最大段长强制封口。
- 工厂按 `asr/executor` 选择执行方式，`engineDir` 默认 `{app}/asr`。第一版 `ChildProcess` 返回 `nullptr` + `NotSupported(104)`，
  **不等于** `asr/pipeline=legacy`（后者仍走旧子进程链路）。`InProcessDllBackend` 负责 `EngineRequest` → `subrec_asr_config` 和结果缓冲转换。
- 除 `requestCancel()` 可从任意线程打断解码外，后端方法只在 `LiveAsrWorker` 线程串行调用。`open` 加载模型，失败码为 301/302/303/305/310；
  `info` 报告 `executor`（`inproc` / `child` / `fake`）、实际后端 `backendUsed`（如 `cpu`）、DLL 版本串 `engineVersion` 与 `capiVersion`。
  ABI v1 只导出接口版本号，同进程后端据此填 `engineVersion = "capi/1"`，不推断模型或 sherpa 版本。
- `requestCancel()` 可与 `open` / `accept` / `markBoundary` / `poll` / `flush` 并发。worker **持有自身互斥锁**时调用它，
  后端须通过原子标志或其他非阻塞机制请求打断解码并立即返回，不得等待 worker 线程、获取可能被 worker 持有的阻塞锁、
  回调 sink / `LiveAsrWorker` 或抛出异常。调用方保证它**不与 `close()` 并发，也不在 `close()` 之后调用**。
  worker 在同一互斥锁下登记开始关闭，登记后不再取消。`InProcessDllBackend` 在句柄发布前记住取消请求，发布后只调用 C ABI 的原子取消入口。
- `accept` 输入 16 kHz 单声道 float PCM，`first16k` 必须连续；暂停、恢复、丢旧等跳变前先 `markBoundary` 强制封口。
  `accept` 可同步执行 VAD 封口与定稿解码，调用方据此统计 RTF。`poll` 非阻塞，结果**追加**到 `out`；
  `flush` 在录制结束时刷出剩余 final 到 `out`；`close` 幂等，析构时也调用。

### 15.2 动态加载器（`asr_engine_library.h`）

```cpp
class AsrEngineLibrary {
public:
    struct Api {
        subrec_asr_get_api_version_fn getApiVersion = nullptr;
        subrec_asr_set_log_callback_fn setLogCallback = nullptr;
        subrec_asr_engine_create_fn create = nullptr;
        subrec_asr_engine_destroy_fn destroy = nullptr;
        subrec_asr_engine_accept_fn accept = nullptr;
        subrec_asr_engine_mark_boundary_fn markBoundary = nullptr;
        subrec_asr_engine_poll_fn poll = nullptr;
        subrec_asr_engine_flush_fn flush = nullptr;
        subrec_asr_engine_request_cancel_fn requestCancel = nullptr;
        subrec_asr_last_error_fn lastError = nullptr;
    };
    static AsrEngineLibrary &instance();
    static AsrEngineLibrary isolated();
    Status load(const std::filesystem::path &dll);
    bool loaded() const noexcept;
    const Api &api() const noexcept;
};
```

进程内单例，初始 `NotReady`；任意线程可 `load`，只尝试一次（`std::call_once` 语义），成功或失败都缓存，加载后不卸载。
测试可用 `isolated()` 创建独立的单次加载器，既不重置也不共享单例缓存。未通过符号或版本检查的模块不发布。
调用方可传入 Qt 风格的正斜杠路径；加载器负责转换为绝对路径，并在 Windows 上规范化路径、改用反斜杠。
Windows 安装路径需在 `MAX_PATH` 限制内。
Windows 用 `LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH)` 加载 `{app}/asr/subrec_asr_engine.dll`，
让 `onnxruntime.dll` 等依赖从同目录解析；`GetProcAddress` 解析 §16 全部符号并校验版本。其他平台仅测试用 `dlopen`。
主库缺失或加载失败（含依赖缺失）→ `EngineRuntimeMissing(301)`，系统加载失败的详情包含 `GetLastError()` 数值或 `dlerror()` 文本；
缺符号或版本不符 → `EngineSymbolMissing(302)`；成功后 `api()` 只读。

## 16. A12：C ABI DLL 导出头（`tools/asr_host/capi/subrec_asr_capi.h`）

设计 §4.3。`subrec_asr_engine.dll`（MSVC x64 `/MT`）和 MinGW 主程序共享纯 C 头，只依赖 `<stddef.h>`、`<stdint.h>`；
C++ 下用 `extern "C"`。Windows 的 `SUBREC_ASR_API` 按 `SUBREC_ASR_CAPI_BUILD` 取 `__declspec(dllexport)` / `__declspec(dllimport)`，
`SUBREC_ASR_CALL` 为 `__cdecl`；其他平台分别为默认可见性、空。此版本号独立于 legacy IPC 协议版本。

### 16.1 版本、状态码与数据布局

```c
#define SUBREC_ASR_CAPI_VERSION 1u
typedef int32_t subrec_asr_status;
enum {
    SUBREC_ASR_OK = 0,
    SUBREC_ASR_E_INVALID_ARGUMENT = 101,
    SUBREC_ASR_E_CANCELLED = 102,
    SUBREC_ASR_E_OUT_OF_MEMORY = 105,
    SUBREC_ASR_E_INTERNAL = 106,
    SUBREC_ASR_E_NOT_READY = 107,
    SUBREC_ASR_E_ENGINE_LOAD_FAILED = 303,
    SUBREC_ASR_E_CPU_UNSUPPORTED = 305,
    SUBREC_ASR_E_RECOGNIZE_FAILED = 306,
    SUBREC_ASR_E_VAD_LOAD_FAILED = 310,
    SUBREC_ASR_E_BUFFER_TOO_SMALL = 9001
};
typedef enum subrec_asr_result_kind {
    SUBREC_ASR_RESULT_FINAL = 0, SUBREC_ASR_RESULT_STREAM = 1
} subrec_asr_result_kind;
typedef struct subrec_asr_engine subrec_asr_engine;

typedef struct subrec_asr_config {
    uint32_t struct_size;
    const char *model_dir_utf8;
    const char *vad_model_utf8;
    const char *language;
    int32_t num_threads;
    float vad_threshold;
    int32_t vad_min_speech_ms, vad_min_silence_ms, vad_speech_pad_ms, vad_max_segment_ms;
    const char *stream_model_dir_utf8;
    const char *stream_kind;
    int32_t stream_rule1_ms, stream_rule2_ms, stream_rule3_ms;
} subrec_asr_config;

typedef struct subrec_asr_word {
    int64_t begin_ms, end_ms;
    uint32_t text_offset, text_length;
    float prob;
} subrec_asr_word;

typedef struct subrec_asr_result {
    uint32_t struct_size;
    int32_t kind;
    int64_t begin16k, end16k;
    int64_t utt;
    int32_t endpoint, forced_cut;
    float decode_ms;
    char language[16], emotion[32], event[32];
    char *text;             uint32_t text_capacity;      uint32_t text_length;
    subrec_asr_word *words; uint32_t words_capacity;     uint32_t words_count;
    char *word_text;        uint32_t word_text_capacity; uint32_t word_text_length;
} subrec_asr_result;
```

- 状态码与 `subtitle::ErrorCode` 数值一致，`9xxx` 为本 ABI 专用。入 / 出参结构 `config`、`result` 首字段为 `uint32_t struct_size`，
  只追加字段，按大小使用双方已知的前缀。`word` 是结果数组元素，`begin_ms/end_ms` 为绝对毫秒，`text_offset/text_length` 指向 `word_text`，`prob < 0` 表示未提供。
- `model_dir_utf8` 指向 SenseVoice 目录（`tokens.txt`、`model.int8.onnx`）；`vad_model_utf8` 是 `silero_vad.onnx` 全路径，
  `NULL` 或空串时取引擎 DLL / 共享库自身目录下的 `silero_vad.onnx`，不回退到宿主可执行文件目录，也不读取 legacy 环境变量
  `SUBREC_ASR_VAD_MODEL`。`language` 如 `zh` / `auto`；`num_threads` 只用于识别模型，Silero 固定 1 个线程；应用默认 2（逻辑核少于 8 个时为 1，2026-12-26），其余线程由 ORT 以普通优先级运行。
- `stream_kind="rolling"`：不加载第二个模型，定稿模型反复重读未说完的句子出草稿，并在标点处提前定稿；检测器没有人声而声音高于 −45 dBFS 时，
  每 2 s 试识别最近 5 s，得到 4 个字以上即按唱歌处理，逐行输出，直到 2 s 没有新字。唱歌时一行满 6 个字后才在标点或停顿（≥ 0.9 s 且不小于本行字间隔中位数的 2 倍）处断开，不足 6 个字要停 1.8 s，一行最长约 9 s。
- 其余 `stream_kind` 下，`stream_model_dir_utf8` 为 `NULL` 或空串时关闭草稿；`stream_kind` 支持 `paraformer` / `zipformer2-ctc` / `transducer`，
  三条端点规则用毫秒（§3）。真引擎启用草稿而未指定种类时使用 `paraformer`；草稿模型加载失败或流式解码发生运行错误时，记录日志并继续 SenseVoice 定稿。
  结果 `kind` 取 `subrec_asr_result_kind`，其他识别字段语义同 §15.1。

### 16.2 导出函数与调用约定

每个导出另提供同签名、同调用约定的函数指针类型 `<导出名>_fn`，供 §15.2 的符号表使用。日志回调类型与十个导出如下：

```c
typedef void (SUBREC_ASR_CALL *subrec_asr_log_fn)(int32_t level, const char *utf8, void *user);

SUBREC_ASR_API uint32_t SUBREC_ASR_CALL subrec_asr_get_api_version(void);
SUBREC_ASR_API void SUBREC_ASR_CALL subrec_asr_set_log_callback(subrec_asr_log_fn fn, void *user);
SUBREC_ASR_API subrec_asr_status SUBREC_ASR_CALL subrec_asr_engine_create(
    const subrec_asr_config *config, subrec_asr_engine **out);
SUBREC_ASR_API void SUBREC_ASR_CALL subrec_asr_engine_destroy(subrec_asr_engine *engine);
SUBREC_ASR_API subrec_asr_status SUBREC_ASR_CALL subrec_asr_engine_accept(
    subrec_asr_engine *engine, const float *pcm16k, size_t n, int64_t first16k);
SUBREC_ASR_API subrec_asr_status SUBREC_ASR_CALL subrec_asr_engine_mark_boundary(
    subrec_asr_engine *engine, int64_t at16k);
SUBREC_ASR_API subrec_asr_status SUBREC_ASR_CALL subrec_asr_engine_poll(
    subrec_asr_engine *engine, subrec_asr_result *out, int32_t *has_result);
SUBREC_ASR_API subrec_asr_status SUBREC_ASR_CALL subrec_asr_engine_flush(subrec_asr_engine *engine);
SUBREC_ASR_API void SUBREC_ASR_CALL subrec_asr_engine_request_cancel(subrec_asr_engine *engine);
SUBREC_ASR_API uint32_t SUBREC_ASR_CALL subrec_asr_last_error(char *buf, uint32_t capacity);
```

1. `get_api_version` 返回 `SUBREC_ASR_CAPI_VERSION`；`set_log_callback` 转发日志。`create` 加载 VAD、定稿与可选草稿模型，
   返回不透明句柄。**谁分配谁释放**：句柄只由 DLL 的 `subrec_asr_engine_destroy` 释放，调用方不得 `free/delete`；引擎内部结果也由 DLL 释放。
   PCM 与配置字符串（路径为 UTF-8）只在调用期间借用，长期使用须自行复制。不得跨 CRT 传 C++ 对象、`FILE *` 或依赖 `errno`。
2. 同一 engine 的 `accept` / `mark_boundary` / `poll` / `flush` 由单一工作线程串行调用。送样与强制封口见 §15.1；
   `flush` 结束 VAD 并将剩余 final 入队，再用 `poll` 取出。`request_cancel`、`get_api_version`、`last_error` 可从任意线程调用。
   `request_cancel` 只置原子标志，不阻塞、不回调、不抛异常；不得与同一句柄的 `destroy` 并发。
3. `poll` 非阻塞，一次至多一条。`*has_result = 0` 表示暂无结果，`1` 表示已填充 `out` 并出队。
   `text`、`words`、`word_text` 全部拷入调用方提供的缓冲；不足返回 `SUBREC_ASR_E_BUFFER_TOO_SMALL(9001)`，**结果不出队**，
   按 `text_length`、`words_count`、`word_text_length` 扩容后重试。两种文本长度均为 UTF-8 字节数，不含结尾 0，
   按长度读取；`words_count` 是元素个数。容量为 0 时对应指针可为 `NULL`。
4. DLL 侧每个导出均在内部收口 C++ 异常，绝不跨边界抛出。返回状态的入口统一用 `guarded`：`std::bad_alloc` → 105，
   其他 `std::exception` 或未知异常 → 106，并记录线程局部错误（分别为 `out of memory`、`what()`、`unknown exception`）。
   `subrec_asr_last_error` 复制到调用方缓冲，返回所需字节数（含结尾 0），`buf` 可为 `NULL`。

仅 `subrec_asr_engine_fake`：沿用 `SUBREC_ASR_TEST_HOOKS=1` 门控，`model_dir_utf8` 必须是可读取的目录，
不要求真实模型。可将 `language` 设为 `fake:throw`、`fake:bad_alloc` 或 `fake:slow`，在定稿解码时分别注入
运行时异常、内存不足或可取消等待；不扩展 ABI，也不启用 legacy 的进程级崩溃钩子。

## 17. A13：`LiveAsrWorker`、落盘 / 终稿、时间轴与 `SubtitleSession`

### 17.1 实时识别线程（设计 §4.4，`subtitle/runtime/live_asr_worker.h`）

```cpp
struct LagPolicy {
    int maxLagMs = 8000;
    int keepMs = 2000;
    int feedChunkMs = 200;
    int idleSleepMs = 10;
    int tapEmergencyPercent = 80;
};

struct DroppedRange {
    int64_t begin16k = 0, end16k = 0;
    bool archived = true;
};

struct LiveAsrStats {
    uint64_t blocks = 0, gapSamples = 0, splices = 0;
    uint64_t lagDropEvents = 0, lagDroppedSamples16k = 0, tapEmergencyDrops = 0;
    int64_t received16k = 0, fed16k = 0;
    double lagSec = 0, rtfEwma = 0;
};

class IAsrResultSink {
public:
    virtual ~IAsrResultSink() = default;
    virtual void onResults(std::vector<AsrResult> results) = 0;
    virtual void onBoundary(int64_t at16k) = 0;
    virtual void onDropped(DroppedRange range) = 0;
    virtual void onFailed(Status status) = 0;
    virtual void onFinished(int64_t total16k) = 0;
};

class LiveAsrWorker {
public:
    struct Deps {
        std::shared_ptr<AudioTap> tap;
        IAsrBackend *backend = nullptr;
        IAudioArchiveSink *archive = nullptr;
        ITimelineMapper *timeline = nullptr;
        IAsrResultSink *sink = nullptr;
        IClock *clock = nullptr;
        LagPolicy lag;
        BackendConfig request{};
        int tapCapacityMs = 30000;
    };
    explicit LiveAsrWorker(Deps deps);
    ~LiveAsrWorker();
    LiveAsrWorker(const LiveAsrWorker &) = delete;
    LiveAsrWorker &operator=(const LiveAsrWorker &) = delete;
    Status start();
    void requestStop() noexcept;
    bool join(std::chrono::milliseconds timeout);
    LiveAsrStats stats() const;
};
```

`SubtitleSession` 所在线程构造、启动、请求停止并限时 `join`。worker 共享 tap，借用会话持有的后端等依赖至 `join` 完成。
会话传入 `Deps::request` 和与创建 tap 时一致的正数 `Deps::tapCapacityMs`。由 **worker 线程**调用 `backend->open(request, ...)`，
退出时负责 `close()`，会话不重复开关后端。`requestStop()` 在尚未关闭时请求取消（§15.1）；析构时若未 join，先请求停止再等待线程退出。
识别只用一个 `std::thread`，仅 Windows 尝试降为 `THREAD_PRIORITY_BELOW_NORMAL`。`IAsrResultSink` 回调均在 worker 线程发出，
不得抛异常、不得在回调中 `join` 或析构 worker；接收方负责以 Qt Queued 方式转投会话线程。
`stats()` 可在任意线程取快照；`lagSec` 为待识别队列快照加上查询时的 `tap->backlogSamples() / 3`，再按 16 kHz 换算为秒。

1. 每轮 `AudioTap::pop` 取尽可用块，按 `pts48k` 补零，经 `MonoResampler16k` 转成 16 kHz。**先**送 `IAudioArchiveSink::append`，
   **再**进入待识别队列。单次 gap 的静音最多入队 `maxLagMs`，超出的前段只补齐归档时间轴，按 16 kHz 丢旧上报。
   无音频可处理时休眠 `idleSleepMs`（≥ 1）。
2. 实时阶段仅按待识别队列自身积压判断常规过载。队列时长 **> `maxLagMs`** 时丢最旧音频，保留最近 `keepMs`，
   累计 `lagDropEvents`、`lagDroppedSamples16k`。此时 `DroppedRange::archived = true`，即丢旧不影响归档内容，不保证已启用或成功落盘。
3. 每次 `accept` 至多 `feedChunkMs`，随后 `poll` → `onResults`。`tapEmergencyPercent` 取 0..100，0 关闭应急丢旧；否则仅当
   `backlogSamples() * 100 > tapCapacityMs * 48 * tapEmergencyPercent` 时调用 §14 的 `dropOldest(keepMs * 48)`。
   实际丢弃另计 `tapEmergencyDrops`；原音频未到归档，**归档用静音补齐**，上报 `archived = false`。
   两条丢旧路径均发 `sink.onDropped(range)`，在 `range.end16k` 登记硬边界，按送样顺序调用 `sink.onBoundary` 和 `backend.markBoundary`，
   即使 `keepMs = 0`、没有下一块也封口。后续 `accept` 若不连续且起点尚未封口，必须先封口。丢旧不调用 `timeline.onSplice`，不计 `splices`。
4. 收到 tap `Eof` 后 flush 重采样器，**不再按 16 kHz 积压丢旧**。识别正常时做完已排队音频，调用后端 `flush` 并交付剩余 final。
   后端失败只报一次 `onFailed`，停止识别、跳过后续后端 `flush`，但继续排空 tap 并归档。无论后端是否失败，正常 `Eof` 均发一次
   `onFinished(received16k)`，总数为完整时间轴样本数，不是已送识别的样本数；`Aborted` / `requestStop` 不 flush、不发 `onFinished`。

### 17.2 独立音频落盘与离线终稿（设计 §4.5）

**`subtitle/runtime/audio_archive_sink.h`**：归档是旁路，不是实时识别的数据源。

```cpp
class IAudioArchiveSink {
public:
    virtual ~IAudioArchiveSink() = default;
    virtual bool enabled() const noexcept = 0;
    virtual Status begin(const std::filesystem::path &mp4) = 0;
    virtual Status append(const float *pcm16k, size_t n, int64_t first16k) = 0;
    virtual void markBoundary(int64_t at16k) noexcept = 0;
    virtual Status finish(bool keepFile) = 0;
    virtual std::filesystem::path path() const = 0;
    virtual Status lastError() const = 0;
};
```

- `begin` / `finish` 在会话线程，`append` / `markBoundary` 只在 worker 线程。归档写失败只记 `lastError`，不影响识别与录制；
  录制失败或用户关闭归档时 `finish(false)` 删除文件。预留 `WavArchiveSink` 写 16 kHz s16 WAV，原子回填 RIFF。
- 默认 `NullAudioArchiveSink` 不落盘，`enabled()` 为 false，`path()` 为空，`markBoundary` 空操作，其余方法返回 `Status::success()`。

**`subtitle/runtime/offline_finalizer.h`**：离线补跑不阻塞实时稿写出。

```cpp
struct FinalizeContext {
    std::filesystem::path mp4, srt, archiveWav;
    std::vector<DroppedRange> dropped;
    std::vector<int64_t> boundaries16k;
    int64_t total16k = 0;
    bool mp4Finalized = false;
};

class IOfflineSubtitleFinalizer {
public:
    virtual ~IOfflineSubtitleFinalizer() = default;
    virtual bool accepts(const FinalizeContext &) const = 0;
    virtual Status run(const FinalizeContext &, SubtitleDocument &doc, const std::atomic<bool> &cancel) = 0;
};

using IOfflineFinalizer = IOfflineSubtitleFinalizer;
```

- `archiveWav` 为空表示无归档；`dropped` 记录实时丢旧区间，`boundaries16k` 记录暂停 / 恢复硬边界。`SubtitleSession` 在实时结果写出
  `name.srt` **之后**询问 `accepts()`，仅为 true 时在后台线程 `run()`。实现可只替换 `dropped` 区间或全篇；`cancel` 置位时尽快返回 `Cancelled(102)`。
- 补跑成功时将实时稿另存 `name.live.srt`，再由 `SubtitleMerger::finalize` 原子覆盖 `name.srt`。默认 `NullOfflineSubtitleFinalizer`
  的 `accepts()` 为 false，`run()` 返回 `NotSupported(104)`，直接以实时结果定稿。

### 17.3 暂停 / 恢复时间轴（设计 §4.6，`subtitle/runtime/timeline_mapper.h`）

```cpp
class ITimelineMapper {
public:
    virtual ~ITimelineMapper() = default;
    virtual void reset() noexcept = 0;
    virtual void onSplice(int64_t tap48k) = 0;
    virtual int64_t toOutput16k(int64_t tap48k) const noexcept = 0;
    virtual int64_t toOutputMs(int64_t tap48k) const noexcept = 0;
    virtual const std::vector<int64_t> &boundaries16k() const noexcept = 0;
};
```

`TimelineMapper` 是具体类 `PauseTimelineMapper` 的别名，注入依赖使用 `ITimelineMapper`。映射器只在 worker 线程使用。
tap `pts48k` 来自编码器 `apts`，暂停期间不推帧，已与 MP4 音频时间轴一致，
第一版 `m_offset48k` 恒为 0，不重复扣除暂停时长。`reset()` 清空边界并将偏移归零；`toOutput16k`、`toOutputMs`
分别返回 `(tap48k + m_offset48k) / 3`、`(tap48k + m_offset48k) / 48`。仅真实暂停 / 恢复（块带暂停 `splice` 或 `spliceRequested()` 后无新块）
调用 `onSplice` 并计 `splices`；应急丢旧后下一块的合成 `splice` 已由丢旧终点封口，不重复登记，即使该块的 pts 另有断档。
映射后仅在列表为空或新值大于末项时追加，`boundaries16k()` 严格升序。暂停和丢旧硬边界均通过 `IAsrResultSink::onBoundary` 交给会话。

### 17.4 单次录制会话（设计 §4.7，`subtitle/service/subtitle_session.h`）

```cpp
struct SubtitleSessionDeps {
    std::unique_ptr<subtitle::IAsrBackend> backend;
    std::unique_ptr<subtitle::IAudioArchiveSink> archive = std::make_unique<subtitle::NullAudioArchiveSink>();
    std::unique_ptr<subtitle::IOfflineSubtitleFinalizer> finalizer = std::make_unique<subtitle::NullOfflineSubtitleFinalizer>();
    std::unique_ptr<subtitle::ITimelineMapper> timeline = std::make_unique<subtitle::PauseTimelineMapper>();
    subtitle::IClock *clock = nullptr;
    subtitle::LagPolicy lag;
};

class SubtitleSession : public QObject {
    Q_OBJECT
public:
    SubtitleSession(subtitle::JobId id, SubtitleSessionDeps deps, QObject *parent = nullptr);
    ~SubtitleSession() override;
    subtitle::ServiceDiagnostics diagnostics() const;
    bool isStopped() const;
    void shutdown(bool timedOut);

public slots:
    void start(QString mp4, std::shared_ptr<subtitle::AudioTap> tap, subtitle::EngineRequest request,
               subtitle::CueConfig cue, subtitle::LiveConfig live);
    void endRecording(bool mp4Finalized);
    void cancel();

signals:
    void stateChanged(subtitle::JobId id, QString state, double lagSeconds);
    void currentSplitChanged(subtitle::JobId id, QString confirmed, QString tentative);
    void finished(subtitle::JobId id, QString srtPath);
    void failed(subtitle::JobId id, int code, QString message);
};
```

- 每次录制一个会话，运行在 `SubtitleService` 持有的 `"subtitle"` QThread，**不在 GUI 线程写盘**。会话组合 `LiveAsrWorker`、
  `SubtitleMerger`、`SubtitleDocument` 和 `SentenceFixer`，将结果与边界交给 `onFinal` / `onStream` / `onSplice`；草稿只显示、不进 SRT，cue 不跨硬边界。
- 实时稿经 `flushPart` 节流写 `.srt.part`；`endRecording` 投递后立即返回，待 tap `Eof` 与剩余 final 到齐，MP4 成功收尾才 `finalize` 原子写 `.srt`，
  再按 §17.2 判断是否补跑。`endRecording(false)` 不写 `.srt`，`cancel()` 请求停止。
- 会话状态仅 `Live` / `Finishing` / `Done` / `Failed`，不使用 L0–L4、rec 证据链、宿主重启或毒段。§1.5 D4 的 `lagging` 是服务层短暂提示，
  不是新增会话状态。P3 将 `subtitle_session.h` 登记到 `subtitle/m0_check/CMakeLists.txt` 的 Qt 头列表，其余 runtime 头按纯 C++ 检查。

### 17.5 P3 接入与兼容（2026-12-19）

- `SubtitleService::setBackendFactory(subtitle::AsrBackendFactory *factory)` 借用工厂，不接管所有权。工厂须活到服务析构完成。
  主程序仅在 `{app}/asr` 中存在平台引擎文件（`subrec_asr_engine.dll`、`libsubrec_asr_engine.so` 或 `libsubrec_asr_engine.dylib`）时注入默认工厂。
  OBS `reloadSettings()` 对默认工厂按其实际目录重新预检；默认工厂 `create(InProcess)` 成功的 `Status::message` 提供 UTF-8 库路径，
  预检只构造轻量对象并检查普通文件，不调用 `open`，不加载或缓存 DLL。自定义工厂不参与预检。录制用的 `create` 在 `"subtitle"` 线程执行，`open` 在 worker 线程执行。
  未注入工厂或缺文件时 `available=false`、服务状态为 `unavailable`，`beginRecording()` 返回空，不创建 WAV、不启动旧宿主。关闭字幕时 UI 仍优先显示 `off`。
  录制时 DLL / 模型加载失败为 `unavailable`、`available=false`、级别 4，不自动回退旧宿主。
- `asr/mode=off` 不创建任务。显式 `asr/pipeline=legacy` 走 `IngestWorker` + `SubtitleJobRunner`，`obs` 走 `SubtitleSession`，默认 `obs`。
  唯一兼容例外：未写 `asr/pipeline`、没有注入后端工厂且通过既有测试门控指定了 `SUBREC_TEST_ASR_EXE` 或 `SUBREC_TEST_ASR_FAKE`，
  视为仅注入旧宿主，走 legacy。每次 `beginRecording` 固定本次路由，重载设置不切换在途任务的 tap 消费者。
- OBS 的 `asr/executor=inproc|child` 默认 `inproc`（`child` 仍为预留）。`asr/maxLagMs`、`asr/keepMs` 覆盖 `LagPolicy` 初值，
  服务保证 `maxLagMs >= 1000` 且 `feedChunkMs <= keepMs < maxLagMs`，连续读到非法设置只告警一次。OBS 固定使用 `CueConfig{}`，不可配置（`maxDurationMs` 自 2026-12-27 起为 10000，慢歌的一句不拆开）。
  仅 `live` 中文录制按 `asr/streamModelId` 请求草稿；`after` 不显示实时行、不启用草稿，OBS 仍由 worker 消费音频，收尾时定稿。
  流式结果仅进 `onStream`，`subtitle::AsrResult` 追加注册为 Qt 元类型。
- 第一个 final 立即写 `.srt.part`，后续变更按 `LiveConfig::partFlushIntervalMs` 合并重写。正常定稿需要 EOF 与 MP4 成功收尾：
  原子写 `.srt`，尝试写 `incomplete=false` 的 `.subrec.json`，然后删除 `.part`。`.srt` 是主产物，sidecar 失败只记日志，不把成功定稿改成失败。
  `archive->begin()` 失败也只记日志，识别继续。
- 录制失败 `endRecording(false)`、主动 `cancel()` 和识别失败都在报告终态前无节流地重写 `.srt.part`，保存已接收的 final，不生成 `.srt`。
  恢复写失败只记日志，不覆盖原错误；主动取消仍报 `JobCancelled(600)`。已写出实时稿后取消离线补跑不破坏该稿。
- `SubtitleSession::shutdown(bool timedOut)` 仅供会话线程内部协作。`shutdown(false)` 先对在录会话 `tap->finish()` 排空，
  未正常收尾的 MP4 只强制写 `.part`；已停录的会话在预算内仍可正常定稿。到期后 `shutdown(true)` 停止未完成的识别，
  已 `ended && mp4Finalized` 的会话用当前文档直接 `finalize(.srt)`，尝试写 `incomplete=true` 的 sidecar 并清除 `.part`，不启动补跑；
  未收尾或定稿失败则强制写 `.part`。关停导致的不完整输出报 `ShutdownIncomplete(602)`，提示「字幕未完成，已保存恢复数据」，不静默回到 `idle`。
  `timeoutMs` 是排空和正常定稿的等待预算，不保证进程在该时限内退出。析构等待 worker 归还借用的依赖；3 秒 join 超时记日志，仍须等待后端当前调用返回。
- `SubtitleSession::diagnostics()` 与 `isStopped()` 只在会话线程读取。显示与 `.part` 检查保持 100 ms 节拍，常规进度每约 300 ms 推送，状态切换立即推送。
  GUI 经 `serviceDiagnostics()` 获取按任务隔离的值快照，
  OBS 字段为 `received16k`、`fed16k`、`backlogSamples48k`、`splices`、`lagSec`、`rtfEwma`、`lagDropEvents`、
  `lagDroppedSamples16k`、`tapEmergencyDrops`。`[SubDiag:obs]` 的 `dropped` / `gap` 行含 `job`、`begin16k`、`end16k`、`archived`（丢弃位置在归档之后）
  和 `archive`（实际启用归档）。所有跳过区间都进 `FinalizeContext::dropped`，硬边界不跨 cue；`boundaries16k` 与 `splices` 只记真实暂停 / 恢复。
- §17.1 的 worker 原始计数包含超长 PTS 空洞。会话按回调顺序区分：队列丢旧在发布统计前立即封口，空洞边界延迟到送样位置，
  可能先收到下一段丢旧。跳过空洞和裁掉其补零尾部不计入服务的积压事件与样本数，不触发 `lagging`。真实队列丢旧或 tap 应急丢旧时，
  录制状态立即提示 `lagging`；距最后一次丢旧至少 3 秒且 `lagSec < keepMs / 1000` 后恢复 `live`。停录、失败和完成优先于该提示。

---

## 18. 模块拆分（2026-12-29，进程内管线）

### 18.1 文字处理链（`subtitle/text/`，CMake 目标 `subtitle_text`）

- `text_pipeline.h`：`ITextStage`（一个文字处理环节）与 `TextPipeline`（按 `add()` 的先后执行）。草稿只经过
  `handlesDrafts()` 为 true 的环节，定稿经过全部环节；环节把 `text` 清空即丢弃这一句，排版仍会收到它并记为 `Dropped`。
- `glossary_stage.h`：第一环，常用词纠正和词库，草稿和定稿都改。
- 位置：`SubtitleSession` 收到识别结果后、交给 `SubtitleMerger` 之前，在字幕线程执行。
- `SentenceFixer`（规整、去误识别、合并短句）仍在 `SubtitleMerger` 内：它与旧管线共用，行为冻结。
- 新增文字功能：在 `subtitle/text/` 写一个 `ITextStage`，在 `SubtitleSession::Impl` 的构造函数里 `text.add(...)`。

### 18.2 识别引擎内部（`tools/asr_host/capi/`，C ABI 不变）

| 文件 | 管什么 | 依赖 |
|---|---|---|
| `clause_rules.h` | 两次重读之后哪一部分可以定稿：`cutSpeech`（说话）、`cutLyrics`（歌词） | 只看文字和时间 |
| `song_tracker.h` | `SongTracker`：什么时候试听、一句歌词从哪开始、什么时候唱完 | `clause_rules.h` |
| `rolling_draft.h` | `RollingDraft`：多久重读一次；每遍之后定稿哪部分、剩下的当草稿 | 上面两个 |
| `pcm_window.h` | `PcmWindow`：还用得着的那段声音，最安静处切分 | 无 |
| `subrec_asr_capi.cpp` | `CapiEngine`：收声音、VAD、安排先后、调用识别模型、排队交结果；C 接口 | 全部 |

前四个不碰模型，测试在 `tests/asr_host/test_rolling.cpp`（`asr_rolling_tests`）。

### 18.3 管线接口（`subtitle/service/subtitle_pipeline.h`）

- `SubtitlePipeline`：`reload`、`available`、`start`、`stop`、`cancel`、`finish`、`diagnostics`，以及默认不做事的
  `setGlossary`、`onRecorderHealth`、`restoreLive`。除 `finish` 在字幕线程外，全部在界面线程调用且不阻塞。
- `SubtitleStatus`：当前录制在界面上的样子（state、进度、当前这一行、降级级别、错误），由 `SubtitleService` 实现，管线写入。
- 两条管线平级：`obs_pipeline.h`（进程内，默认）与 `legacy_pipeline.h`（独立识别程序）。各自创建、持有自己在字幕线程上的
  对象，互不引用；第一次被选中时才创建，所以默认设置下旧管线的对象不再存在。
- 选择管线只有一处：`subtitle_service.cpp` 的 `ServiceState::pipeline()`，按 `asr/pipeline`；录制开始后不再更换。

### 18.4 旧管线集中存放

旧管线专用的代码只搬位置，内容不变；本文其余章节、`work-packages.md` 和 `docs/obs-handoff/` 里的旧路径按下表对照。

| 原位置 | 现在 | CMake 目标 |
|---|---|---|
| `subtitle/audio/` 的 `pcm_spool`、`ingest_worker` | `subtitle/legacy/` | `subtitle_legacy_core` |
| `subtitle/live/` 的 `degrade_controller`、`host_watchdog` | `subtitle/legacy/` | `subtitle_legacy_core` |
| `subtitle/live/recording_health` | `subtitle/legacy/` | `subtitle_recording_health` |
| `subtitle/host/` 的 `asr_host_client*`、`job_limits.h` | `subtitle/legacy/` | `subtitle_host` |
| `subtitle/host/asr_protocol` | `subtitle/legacy/` | `subtitle_protocol` |
| `subtitle/service/` 的 `subtitle_job_runner`、`refine_scheduler`、`legacy_pipeline` | `subtitle/legacy/` | `subtitle_legacy` |
| `tools/asr_host/src/` 的 `main`、`host_*`、`parent_watch`、`protocol_io`、`segment_state_machine`、`spool_tail_reader`、`stream_channel` | `tools/asr_host/legacy/` | `subrec_asr_core`、`subrec-asr` |
| `tools/asr_host/fake_host/` | `tools/asr_host/legacy/fake_host/` | `subrec-asr-fakehost` |
| `subtitle/host/subtitle_metatypes.h`（两条管线共用） | `subtitle/service/` | `subtitle_pipeline` |

- 编译开关 `SUBREC_BUILD_LEGACY_SUBTITLE`，默认 `ON`。`OFF` 时上表的目标和它们的测试都不编译，设置里写 `asr/pipeline=legacy`
  会记一条警告并使用进程内管线。
- 例外：`subtitle_recording_health` 总是编译。录制线程（`thread/ffvencoderthread`）仍在收集丢帧证据，只有旧管线使用。
- 两条管线共用、留在原处：`subtitle/core/`、`subtitle/tap/`、`mono_resampler_16k`、`local_agreement`、`sentence_fixer`、
  `subtitle_merger`，以及 `tools/asr_host/src/` 的识别引擎。
- 删除旧管线（P5，待用户决定）：删两个 `legacy/` 目录、开关为 `ON` 才登记的测试、录制端的丢帧证据收集；之后
  `SentenceFixer` 的规整和去误识别可以搬进文字处理链。

## 附录 A：`design-live-v2.md` §10 迁入原文（2026-11-21 v2，第 554–892 行）

> 以下为迁入时的原文，只把标题各降两级（`##` → `####`）以免与本文节号混淆，正文未改动。其中 §10.1 的结构体是设计草案，
> 实际头文件补了零初值等（见 `subtitle_types.h` 头注释）；T14 及以后的追加不回写到本附录，以 §0–§12 与头文件为准。

#### 10. 模块划分与接口约定（供 Codex / ZCode 并行开发）

目录沿用上版 §11.1（`subtitle/{tap,audio,core,host,service,models}`、`tools/asr_host`、`packaging/asr`），新增 `subtitle/live/`（合并器、降级控制器、看门狗，纯 C++17 + 可注入时钟，便于测试）。以下只写签名。

##### 10.1 共享类型（`subtitle/subtitle_types.h`，M0 冻结；在上版基础上增补）

```cpp
namespace subtitle {
// ---- 上版已有：kTapSampleRate/kAsrSampleRate/kAsrSamplesPerMs、Mode、Word、Segment、Cue、
//      CueConfig、VadConfig、Backend、EngineRequest、Status（见 design-verified.md §11.2）----

using JobId = uint64_t;
using SegId = int64_t;                      // 每个 Job 内单调递增；重启后从 resume 处继续编号

struct LiveConfig {                         // 实时参数（§3.5、§6.3）
    int partialIntervalMs = 1000;           // 0 = 关闭 partial
    int maxSegmentMs = 10000;
    int endpointSilenceMs = 500;
    int appendThrottleMs = 200;
    int partFlushIntervalMs = 10000;        // .srt.part 最长重写间隔
    int threadsWhileRecording = 1;
    // ---- 2026-11-21 新增（§3.6、§4.2、§4.3）----
    int agreementN = 2;                     // LocalAgreement-n，允许 2..3
    int confirmGuardMs = 300;               // 尾部时间护栏
    bool writeConfirmedToPart = false;      // 确认文本是否作为临时 cue 写入 .srt.part（D25，默认关）
    int provisionalMinSegmentMs = 3000;     // 开关打开时，句子至少持续这么久才写临时 cue
    int revisableCues = 2;                  // 录制中句末规则可改写的最近 cue 数
};

struct PartialSegment {                     // 只用于显示，不进 SRT（临时 cue 除外，见 D25）
    JobId job; SegId id;
    int64_t begin16k, upto16k;              // 已识别到的位置（半开）
    std::string text;                       // UTF-8
    std::vector<Word> tokens;               // 2026-11-21 修订：替代 v1 的 stablePrefixChars；带 token 时间戳
    uint32_t seq;                           // 本句内第几次 partial，用于检测漏收
};

struct ConfirmedPrefix {                    // 2026-11-21 新增：LocalAgreement 输出
    JobId job; SegId id;
    std::vector<Word> confirmed;            // 只增不减
    std::string confirmedText, tentativeText;   // 显示用：实色 / 浅色
    int64_t confirmedUpto16k;               // 最后一个确认 token 的结束样本
    bool frozen;                            // L1 冻结
};

struct FinalSegment {                       // 幂等：(job, begin16k, end16k, pass) 唯一
    JobId job; SegId id;
    int64_t begin16k, end16k;
    std::string text, language, emotion, event;   // sherpa C API 字段（fact-check §1-7）
    std::vector<Word> words;                // token 时间戳，相对 begin16k 换算后为绝对 ms
    bool forcedCut;                         // 由 maxSegment / splice 强制封口
    float decodeMs;                         // 用于 RTF 统计
    int pass = 1;                           // 2026-11-21 新增：1 = 实时 final，2 = 句级模型精修
    std::string modelId;                    // 2026-11-21 新增：产生该结果的模型
};

struct RefineRouting {                      // 2026-11-21 新增（§4.3.3，D28）
    bool skipMandarin = true;               // language=="zh" 且 ASCII 占比低于阈值时跳过
    double asciiRatioThreshold = 0.30;
    bool refineAll = false;                 // 用户选「全部句子都精修」
    bool glossaryMissTriggers = true;       // 热词表命中但 pass-1 未输出（M2）
};

enum class SentenceState { InProgress, PartlyConfirmed, Pass1Final, Fixed, Refining, Refined,
                           Dropped, Poisoned, UserEdited };   // §4.3.4

enum class DegradeLevel : int { L0Live = 0, L1FinalOnly = 1, L2CatchUp = 2, L3Deferred = 3, L4Failed = 4 };

struct RecorderHealth {                     // I9：录制侧只读快照
    uint64_t videoTickDrops = 0;            // slotCollisions + laggedTicks
    uint64_t videoFrames = 0;
    uint64_t wasapiDroppedSamples = 0;
};

struct LoadSample {                         // DegradeController 的输入
    int64_t nowMs; double lagSec; double rtfEwma; double sysCpu; double hostCpuCores;
    RecorderHealth health;
};

// 事件总线（Runner 线程内部，及跨线程信号的载荷）
enum class SubtitleEventKind { Partial, Final, Progress, LevelChanged, HostRestarting, HostRecovered,
                               PoisonSkipped, JobDone, JobFailed,
                               Confirmed, Fixed, Refined, RefineProgress, RefineInterrupted };  // 后 5 个 2026-11-21 新增
}
```

##### 10.2 错误码（`subtitle/subtitle_error.h`，在上版 1xx–7xx 基础上只追加）

| 码 | 名称 | 含义 | 处理 |
|---|---|---|---|
| 706 | `HostHeartbeatLost` | 5 s 无 hb | 重启 |
| 707 | `HostDecodeTimeout` | 段级超时 | 重启；同区间第 2 次 → 毒段 |
| 708 | `HostRestartExhausted` | 10 min 内重启 5 次 | L3 |
| 709 | `HostOutOfMemory` | 子进程以 OOM 退出码退出 | L1 → L3 |
| 710 | `HostCpuUnsupported` | `STATUS_ILLEGAL_INSTRUCTION` | 禁用本机字幕 |
| 711 | `HostBlocked` | 启动失败（被安全软件拦截等） | unavailable |
| 610 | `JobDeferred` | 进入 L3（不是错误，用于日志与状态） | — |
| 611 | `JobPoisonSegment` | 跳过毒段 | 定稿后提示 |
| 612 | `JobResumeFromPart` | 从 `.srt.part` 恢复 | — |
| 322 | `GpuDeviceLost` | Vulkan 设备丢失（M2 精修） | 回退 CPU |
| 613 | `RefineSkippedEdited` | 句子已被用户编辑，精修跳过（2026-11-21 新增） | 仅日志 |
| 614 | `RefineInterrupted` | 精修被新录制/退出中断（2026-11-21 新增） | 记断点，稍后续跑 |
| 615 | `RefineKeptPass1` | Whisper 结果为空或判为幻觉，保留初稿（2026-11-21 新增） | 仅日志 |
| 712 | `RefineHostFailed` | 精修宿主实例启动/加载失败或重启耗尽（2026-11-21 新增） | 精修本次放弃，初稿保持可用 |

##### 10.3 各模块接口草案

**A 音频链（`subtitle/tap`、`subtitle/audio`）**——在上版基础上增补：

```cpp
class AudioTap {                                    // 上版签名不变，新增：
public:
    void markSplice() noexcept;                     // 暂停开始与恢复都调用（§8.2）
    struct Block { int64_t pts48k; int samples; bool splice; const float *mono; };
};
class PcmSpool {                                    // 上版签名不变，新增：
public:
    void publish(int64_t committed16k) noexcept;    // 每 100 ms
    int64_t committedSamples() const noexcept;      // 原子读，Runner 线程用
    int64_t takeSplice() noexcept;                  // 返回并清除最近的 splice16k（无则 -1）
};
class IngestWorker {
public:
    IngestWorker(std::shared_ptr<AudioTap>, std::shared_ptr<PcmSpool>, IClock &);
    Status start();   void requestStop();   bool join(std::chrono::milliseconds);
    struct Stats { uint64_t blocks, gaps, gapSamples, splices; };  Stats stats() const;
};
```

**B 字幕核心（`subtitle/core`）**——`buildCues` 增加硬边界：

```cpp
std::vector<Cue> buildCues(const FinalSegment &, const CueConfig &,
                           const std::vector<int64_t> &hardBoundariesMs);   // splice 点
// 其余（normalizeText、isLikelyHallucination、resolveOverlaps、formatSrt/Vtt/Ass、toJson、
// writeFileAtomic）沿用上版 §11.3 B
```

**H 合并器（`subtitle/live/subtitle_merger.h`，新增，纯 C++17）**

```cpp
class SubtitleDocument {                            // 单 Job 的权威 cue 列表
public:
    bool acceptFinal(const FinalSegment &);         // 幂等；end16k <= resume 的重复返回 false；删除同 id 临时 cue
    void addHardBoundary(int64_t at16k);
    void markPoison(int64_t b16k, int64_t e16k);
    int64_t resumePoint16k() const;                 // 最后一个 final 的 end16k
    const std::vector<Cue> &cues() const;
    std::vector<Segment> segmentsForSidecar() const;
    uint64_t revision() const;                      // 每次变更 +1，用于节流写盘
    // ---- 2026-11-21 新增 ----
    void setProvisional(SegId, const ConfirmedPrefix &);    // 仅 writeConfirmedToPart 时调用
    void dropProvisional(SegId);
    std::vector<Cue *> revisableTail(int n);        // 可修订窗口（录制中 n = revisableCues，录完后全篇）
    bool acceptRefined(const FinalSegment &pass2);  // 逐句替换；UserEdited / 非 Pass1Final|Fixed 状态返回 false
    SentenceState state(SegId) const;
    void markUserEdited(SegId);                     // M3 编辑器调用
    double refineProgress() const;                  // 已处理 / 路由命中句数
};
class SubtitleMerger {
public:
    SubtitleMerger(SubtitleDocument &, CueConfig, SentenceFixer &, LocalAgreement &, IClock &);
    void onPartial(const PartialSegment &);         // 喂给 LocalAgreement，更新 currentConfirmed/currentTentative
    void onFinal(const FinalSegment &);             // pass-1：SentenceFixer → CueBuilder → Document
    void onRefined(const FinalSegment &);           // pass-2：SentenceFixer（录完模式）→ acceptRefined
    void onLevelChanged(DegradeLevel);              // L1 冻结确认、L2+ 清除显示
    std::optional<ConfirmedPrefix> current() const; // 显示用，替代 v1 的 currentLine()
    bool shouldFlushPart(int64_t nowMs) const;      // 新 final 或距上次 ≥ partFlushIntervalMs
    Status flushPart(const std::filesystem::path &srtPart, const SrtOptions &);   // 2026-11-21：tmp + 改名
    Status finalize(const std::filesystem::path &srt, const SrtOptions &);   // 初稿定稿：resolveOverlaps + 原子改名
    Status finalizeRefined(const std::filesystem::path &srt, const SrtOptions &, bool userEditedFile);  // 精修稿
    static Status resumeFromPart(const std::filesystem::path &srtPart, SubtitleDocument &);
};

// ---- 2026-11-21 新增：subtitle/live/local_agreement.h（纯 C++17）----
class LocalAgreement {
public:
    LocalAgreement(int n, int guardMs);
    void reset(SegId id);                           // 新段、splice、宿主重启、final 后
    // 返回本次新增确认的 token（可能为空）；已确认部分只增不减
    std::vector<Word> push(const PartialSegment &);
    void freeze();                                  // L1：不再增长
    const ConfirmedPrefix &state() const;
    int mismatchAgainst(const FinalSegment &) const;   // 已确认文本与 final 对应前缀的编辑距离（L-Q1）
    struct Stats { uint64_t pushes, confirmedTokens, regressions, mismatchChars, finalChars; };
    Stats stats() const;
};

// ---- 2026-11-21 新增：subtitle/live/sentence_fixer.h（纯 C++17，句末 2pass 第一层）----
struct FixerRules {
    NormalizeOptions normalize;  HallucinationRules hallucination;
    bool mergeShortCues = true;  int mergeGapMs = 300;
    std::vector<GlossaryEntry> glossary;            // M2：热词词表（词形 + 拼音键 + 是否送 Whisper prompt）
    bool eventTags = false;                         // M2：把 FinalSegment.event 映射为 [音乐]/[掌声]/[笑声]
    ItnRules itnExtra;                              // M3：补充 ITN（默认空）
};
class SentenceFixer {
public:
    explicit SentenceFixer(FixerRules);
    enum class Outcome { Kept, Dropped, MergedIntoPrevious };
    // 在 final 写入 Document 前调用；可改写 doc.revisableTail() 内的 cue
    Outcome apply(FinalSegment &io, SubtitleDocument &doc, bool recording);
};

// ---- 2026-11-21 新增：subtitle/service/refine_scheduler.h（Qt Core，Runner 线程，M2）----
class RefineScheduler : public QObject { Q_OBJECT
public:
    RefineScheduler(AsrHostClientFactory &, RefineRouting, QObject *parent = nullptr);
    void enqueue(subtitle::JobId, const SubtitleDocument &, const QString &spool);  // 初稿定稿后
    static bool routes(const subtitle::FinalSegment &pass1, const subtitle::RefineRouting &);
    void interrupt();                               // 新录制开始 / 退出：kill 精修实例，记断点
    void resume();                                  // 录制结束后续跑（FIFO）
signals:
    void refined(subtitle::FinalSegment pass2);
    void progress(subtitle::JobId, double ratio);
    void finished(subtitle::JobId, int refinedCount, int keptCount);
    void failed(subtitle::JobId, int code, QString message);
};
```

**W 降级与看门狗（`subtitle/live/degrade_controller.h`、`host_watchdog.h`，新增，纯 C++17）**

```cpp
struct DegradeThresholds { /* §6.3 全部阈值、持续时间、最小间隔 */ };
class DegradeController {
public:
    explicit DegradeController(DegradeThresholds);
    // 每 1 s 调用；返回非空表示需要迁移
    std::optional<std::pair<DegradeLevel, std::string /*reason*/>> tick(const LoadSample &);
    void forceLevel(DegradeLevel, std::string reason);   // 崩溃耗尽、OOM、用户手动恢复
    DegradeLevel level() const;
};
struct WatchdogConfig { int hbTimeoutMs = 5000; double decodeRtfLimit = 3.0; int minDecodeTimeoutMs = 10000;
                        int loadTimeoutMs = 60000; int maxRestarts = 5; int restartWindowMs = 600000;
                        int backoffBaseMs = 1000; int backoffMaxMs = 30000; };
class HostWatchdog {
public:
    HostWatchdog(WatchdogConfig, IClock &);
    void onHeartbeat(int64_t seq);  void onBusy(int64_t b16k, int64_t e16k, int64_t samples);
    void onIdle();                  void onLoadStarted(); void onLoaded();
    enum class Verdict { Ok, KillHung, KillDecodeTimeout, KillLoadTimeout };
    Verdict poll(int64_t nowMs) const;
    struct RestartPlan { bool allowed; int delayMs; bool poison; int64_t skipTo16k; bool forceCpu; };
    RestartPlan onExit(int exitCode, bool crashed, int64_t resume16k);
};
struct IClock { virtual ~IClock() = default; virtual int64_t nowMs() const = 0; };   // 测试可注入
```

**C 宿主协议（`subtitle/host/asr_protocol.h`，纯头，两边共用；在上版基础上增补）**

| 方向 | type | 字段 | 新增/变化 |
|---|---|---|---|
| 主→子 | `hello` | `protocol=2` | 版本升到 2 |
| 主→子 | `load` | `EngineRequest` + `LiveConfig` | 加 LiveConfig |
| 主→子 | `open` | `jobId, spoolPath, resumeFrom16k, committed16k, live` | 加 resume、live |
| 主→子 | `append` | `jobId, committed16k` | 节流 200 ms |
| 主→子 | `splice` | `jobId, at16k` | 暂停/恢复都发 |
| 主→子 | `setLevel` | `jobId, level, threads, partialIntervalMs` | **新增**：降级指令（L1 关 partial；L2 线程数降为 1；L3 = `pause`） |
| 主→子 | `pause` / `resume` | `jobId` | **新增**：L3 暂停解码 / 录完恢复 |
| 主→子 | `finish` / `cancel` / `quit` | 同上版 | |
| 子→主 | `hb` | `seq, state, rssMB` | **新增** |
| 子→主 | `busy` | `jobId, kind, b16k, e16k` | **新增**（看门狗） |
| 子→主 | `partial` | `PartialSegment` | **新增**；2026-11-21 修订：加 `tokens[{t, b, e}]` 与 `seq` |
| 子→主 | `final` | `FinalSegment` | 替代上版 `segment`；2026-11-21 修订：加 `pass`、`modelId` |
| 子→主 | `progress` / `done` / `error` / `log` | 同上版 | `progress` 加 `decodeMsTotal` 供 RTF |
| 主→子 | `hello` 参数 `role` | `"live"` / `"refine"` | **2026-11-21 新增**：同一 exe 以两种角色启动；精修实例只接受 `load`/`refine`/`cancel`/`quit` |
| 主→子 | `refine` | `jobId, spoolPath, segments[{id, b16k, e16k}], prompt` | **2026-11-21 新增（M2）**：逐句重识别，按给定边界，不跑 VAD；`prompt` = 热词表拼成的 Whisper `initial_prompt` |
| 子→主 | `final`（pass=2） | `FinalSegment` | 精修结果逐句回报；空/幻觉由主进程判定后保留初稿 |

协议版本保持 `protocol=2`：新增字段都是可选的，旧宿主不发 `tokens` 时 LocalAgreement 退化为按码点比较文本、不加时间护栏（兼容路径，只用于测试）。

```cpp
// subtitle/host/asr_host_client.h（Qt Core，Runner 线程）——在上版基础上增补：
class AsrHostClient : public QObject { Q_OBJECT
public:
    void open(subtitle::JobId, const QString &spool, qint64 resumeFrom16k, qint64 committed16k, bool live);
    void setLevel(subtitle::JobId, subtitle::DegradeLevel, int threads, int partialIntervalMs);
    void pauseJob(subtitle::JobId);  void resumeJob(subtitle::JobId);
    void setPriority(bool belowNormal);              // SetPriorityClass：录制中 BELOW_NORMAL，无录制 NORMAL
    bool assignJobObject(const subtitle::JobLimits &);   // 启动后立即调用
signals:
    void partialReady(subtitle::PartialSegment);  void finalReady(subtitle::FinalSegment);
    void heartbeat(qint64 seq, int rssMB);         void busy(qint64 b16k, qint64 e16k, qint64 samples);
    void exited(int exitCode, bool crashed);       // 上版 crashed() 合并到这里
};
```

**D 编排（`subtitle/service`）**——`SubtitleService` 在上版冻结属性之外**追加**（不改旧名）：

```cpp
    Q_PROPERTY(QString currentLine READ currentLine NOTIFY currentLineChanged)   // 当前句（节流 4 Hz）= confirmed + tentative
    Q_PROPERTY(QString currentConfirmed READ currentConfirmed NOTIFY currentLineChanged)  // 2026-11-21：实色部分
    Q_PROPERTY(QString currentTentative READ currentTentative NOTIFY currentLineChanged)  // 2026-11-21：浅色部分
    Q_PROPERTY(int degradeLevel READ degradeLevel NOTIFY changed)                // 0..4
    Q_PROPERTY(QString degradeReason READ degradeReason NOTIFY changed)          // 中文
    Q_PROPERTY(QString refineState READ refineState NOTIFY refineChanged)        // 2026-11-21（M2）："" | "queued" | "running" | "interrupted" | "done" | "failed"
    Q_PROPERTY(qreal refineProgress READ refineProgress NOTIFY refineChanged)    // 2026-11-21（M2）：0..1
    Q_INVOKABLE void restoreLive();                                              // L3 → L2 手动恢复一次
    Q_INVOKABLE void cancelRefine();                                             // 2026-11-21（M2）
signals:
    void currentLineChanged();
    void refineChanged();                                                        // 2026-11-21（M2）
class SubtitleJobRunner : public QObject { Q_OBJECT              // 上版签名之外新增：
public slots:
    void onHealthSample(subtitle::RecorderHealth);                // 1 Hz，由 Service 从 FFRecorder 拉取后转发
    void onPauseSplice(subtitle::JobId);                          // 冗余通道（IngestWorker 已覆盖，测试用）
signals:
    void currentLineChanged(subtitle::JobId, QString line);
    void levelChanged(subtitle::JobId, int level, QString reason);
    void hostRestarting(int attempt, int delayMs);
};
```

**E 模型管理**：沿用上版 §11.3 E；M1 只需 SenseVoice 单模型 + Silero VAD（随 SenseVoice 一起下载，或因 MIT 许可直接随安装包分发 `silero_vad.onnx`——按 2026-11-20 核实，v6 官方文件为 2.2 MiB，0.6 MB 的是 sherpa 重导出的 v4 系，见 §3.5 与 §16 D22）。

**F UI**：§12。

##### 10.4 工作包、依赖与并行（更新上版 §11.4）

| 包 | 内容 | 独占路径 | 依赖 | 建议 |
|---|---|---|---|---|
| **M0** | 冻结 `subtitle_types.h`（含 §10.1 新增）、`subtitle_error.h`、`tap/*.h`、`host/asr_protocol.h`（protocol 2）、`live/*.h` 接口、CMake 骨架 | `subtitle/*.h`、`subtitle/live/*.h`、`subtitle/CMakeLists.txt` | 本文 | Codex，先合入 |
| **S0** | PC3 Spike：MSVC 宿主原型，SenseVoice + Silero VAD **尾随增长中的 WAV** 实时出 partial/final；测 RTF（1 线程、BELOW_NORMAL）、partial 成本、RSS、启动/加载耗时 | `tools/asr_host/`（原型） | 无 | ZCode |
| **A** | AudioTap（含 splice）、FIR、PcmSpool（publish/splice）、IngestWorker | `subtitle/tap/*.cpp`、`subtitle/audio/**` | M0 | Codex |
| **B** | Normalizer、幻觉过滤、CueBuilder（硬边界）、Writers | `subtitle/core/**` | M0 | Codex |
| **H** | SubtitleDocument、SubtitleMerger、resumeFromPart；**2026-11-21 增：LocalAgreement、SentenceFixer（M1 基础规则 + 可修订窗口）、临时 cue 路径（开关默认关）、`.srt.part` tmp+改名** | `subtitle/live/subtitle_merger.*`、`local_agreement.*`、`sentence_fixer.*` | M0、B 的接口（可先用 stub） | Codex |
| **R**（M2，2026-11-21 新增） | RefineScheduler、路由、逐句替换、编辑保护、断点续跑、`name.live.srt` | `subtitle/service/refine_scheduler.*`、`tests/subtitle_refine/**` | H、D、C 的 `refine` 命令、M2 Whisper 引擎 | Codex |
| **K**（M2/M3，2026-11-21 新增） | 热词词表（拼音近似匹配）、事件标签映射、补充 ITN 规则 | `subtitle/core/glossary.*`、`event_tags.*`、`itn_extra.*` | B、H 的 `FixerRules` | Codex 或 ZCode（纯规则，可并行） |
| **W** | DegradeController、HostWatchdog | `subtitle/live/degrade_*`、`host_watchdog.*` | M0 | Codex（纯逻辑，表驱动测试） |
| **C** | 宿主：IO/解码双线程、SpoolTailReader、VAD 段状态机（端点/强切/splice）、partial 调度、sherpa 引擎、fake 引擎（可注入延迟/崩溃/卡死/OOM/非法指令）、父进程看门 | `tools/asr_host/**`、`packaging/asr/**` | M0、S0 | ZCode |
| **D** | AsrHostClient（Job Object、优先级）、Runner（集成 H/W）、Service（新增属性） | `subtitle/host/*.cpp`、`subtitle/service/**` | M0；H、W、C-fake（可用 stub） | Codex |
| **E** | 模型下载（M1 单模型） | `subtitle/models/**` | M0 | ZCode |
| **F** | U8 转发 + `currentLine`/降级提示、悬浮条当前句、设置项 | `ui/backend/subtitle_*`、`ui/qml/**` 新文件、`FloatingBar.qml` 局部 | 属性表 | ZCode |
| **G** | I1–I10 集成、`subtitle_pipeline` e2e、AutoTest 场景、CI | 热点文件 | A–F、H、W | Codex |

**依赖顺序**：M0 →（A、B、W、C+S0、E、F 并行）→ H（需要 B）→ D（需要 H、W、C-fake）→ G → PC3。
**Codex 主线**：M0 → A → B → H → W → D → G（时间轴、线程、状态机）。**ZCode 主线**：S0 → C → E → F（外部依赖、子进程、界面）。交汇点：M0 头文件、协议表、fake 宿主的命令行参数约定。

**2026-11-21 补充**：M1 的 H 包多出 LocalAgreement 与 SentenceFixer，两者都是纯函数/纯对象，可在 B 之后、D 之前完成，不改变依赖顺序；C 包只需在 partial 中多输出 tokens。M2 的 R 包依赖 Whisper 引擎（M2 C 包扩展）与 D；K 包只依赖 `FixerRules` 接口，可与 R 并行。
