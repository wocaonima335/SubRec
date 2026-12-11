# AI 字幕：主进程 ⇄ subrec-asr IPC 协议（protocol = 2）

状态：M0 冻结（2026-11-22）。依据 `design-live-v2.md` §7.2–§7.6、§10.3 C、§11.1；上版 `design-verified.md` §11.3 C。
2026-12 T14（WP-3.1）按 M0 追加 A1–A4（G0 预批）只追加了可选字段与 `stream` 消息，protocol 仍为 2；§10 接口约定已迁入本目录 `interface-contract.md`，以仓库版本为准。
代码契约：`subtitle/host/asr_protocol.h`（结构体、常量、`encode`/`decode`），本文与之逐字段一致；任何一方修改都要同时改另一方，并经 Codex 终端与 ZCode 终端双方同意。
子进程：源码在 `tools/asr_host/`（CMake 工程 `SubRecAsrHost`），安装后为 `{app}\asr\subrec-asr.exe`（安装目录名仍叫 `asr/`）。

## 1. 通道与通则

- 通道：`QProcess` 的 stdin（主→子）/ stdout（子→主）匿名管道。子进程启动第一件事：`_dup(1)` 保存协议句柄，再 `_dup2(_fileno(stderr), 1)`，第三方库的任何 printf 都进 stderr；stderr 由主进程限速记日志。
- 编码：UTF-8 JSON，一行一个对象，以 `\n` 结尾。单行上限 `kMaxLineBytes` = 1 MiB（不含 `\n`），超限视为 `HostProtocolError`(703) → 主进程重启子进程。
- 每个对象有字符串字段 `type`。新增字段一律可选：接收方忽略不认识的字段；缺省字段取 `asr_protocol.h` 结构体默认值。
- 不认识的 `type`：`decode` 返回空并给 `NotSupported`(104)；接收方记日志后忽略（**不**视为协议错误，便于向前兼容）。必需字段缺失或类型错误：`HostProtocolError`(703)。
- 数字：JSON number。`jobId`、16k 样本号、毫秒都必须 < 2^53（主进程用 `QJsonDocument`，以 double 存数）。
- 时间：带 `16k` 后缀的字段是 spool 的 16 kHz 样本号，区间半开 `[b, e)`；`tokens` / `words` 里的 `b`、`e` 是**成片绝对毫秒**（= 16k 样本号 / 16）。
- 版本：`kProtocolVersion = 2`。`hello` 版本不一致 → `HostVersionMismatch`(704)，不重试。
- 错误码：`error.code` 与子进程退出码使用 `subtitle/subtitle_error.h` 的 `ErrorCode` 数值。

## 2. 命令行参数

| 参数 | 取值 | 说明 |
|---|---|---|
| `--role=` | `live`（默认）/ `refine` | 同一 exe 两种角色；`refine` 实例只接受 `hello`/`load`/`refine`/`cancel`/`quit`（`proto::acceptedByRole`） |
| `--parent-pid=` | 父进程 pid | 父进程看门线程（`OpenProcess(SYNCHRONIZE)` + `WaitForSingleObject`），父进程消失即自杀 |
| `--engine=` | `sherpa-onnx` / `whisper.cpp` / `fake` | 可被 `load.request.engineId` 覆盖 |
| `--fake=` | `k=v,...` | 假引擎参数，见 §8；仅测试钩子开启时生效 |
| `--log-level=` | `error`/`warn`/`info`/`debug` | 影响 `log` 消息与 stderr |
| `--version` | — | 打印 `subrec-asr <ver> protocol=2` 到 stdout 后退出（不走协议，供安装检查） |

## 3. 主进程 → 子进程

| type | 字段 | 说明 |
|---|---|---|
| `hello` | `protocol`=2, `role` | 握手，启动后立即发送 |
| `load` | `request`{EngineRequest}, `live`{LiveConfig}, `fakeOptions`? | 回 `loaded` 或 `error` |
| `open` | `jobId`, `spoolPath`, `resumeFrom16k`, `committed16k`, `live` | 开始尾随 spool；`resumeFrom16k` 用于断点续识别（§7.4），VAD 从静音初始化；`live=false` 为 after / L3 补识别 |
| `append` | `jobId`, `committed16k` | 节流 200 ms（`LiveConfig.appendThrottleMs`），后发覆盖先发 |
| `splice` | `jobId`, `at16k` | 暂停开始与恢复都发；子进程在 `at16k` 强制封口并立即出 final，丢弃该段未发出的 partial |
| `setLevel` | `jobId`, `level`(0..4), `threads`, `partialIntervalMs` | 降级：L1 `partialIntervalMs=0`；L2 `threads=1`；L3 主进程改发 `pause` |
| `pause` | `jobId` | L3 暂停解码（spool 照常增长，子进程只保留握手与 hb） |
| `resume` | `jobId` | 录完恢复（主进程同时 `SetPriorityClass(NORMAL)`） |
| `finish` | `jobId`, `total16k` | 录制结束；子进程封口最后一段，全部 final 发完后回 `done` |
| `cancel` | `jobId` | 回 `cancelled` |
| `quit` | — | 正常退出（退出码 0） |
| `refine` | `jobId`, `spoolPath`, `segments`[{`id`,`b16k`,`e16k`}], `prompt` | M2，仅 `role=refine`：按给定边界逐句重识别，不跑 VAD；逐句回 `final`(pass=2)，全部完成回 `done` |

`EngineRequest` 的 JSON：`{engineId, modelId, modelDir(UTF-8), language, threads, backend:"auto"|"cpu"|"vulkan"|"cuda", vad:{threshold, minSpeechMs, minSilenceMs, speechPadMs, maxSegmentMs}, initialPrompt}`。
`LiveConfig` 的 JSON：与 `subtitle_types.h` 的成员同名（`partialIntervalMs, maxSegmentMs, endpointSilenceMs, appendThrottleMs, partFlushIntervalMs, threadsWhileRecording, agreementN, confirmGuardMs, writeConfirmedToPart, provisionalMinSegmentMs, revisableCues`）；子进程只使用前 3 项与 `threadsWhileRecording`，其余原样忽略。

**T14 追加（2026-12，M0 追加 A4，protocol 仍为 2）**：`EngineRequest` 末尾可选 `stream`{`engineId`, `modelId`, `modelDir`?(UTF-8), `kind`, `threads`, `endpoint`{`rule1SilenceMs`, `rule2SilenceMs`, `rule3MaxMs`}}（↔ `EngineRequest::stream`，`std::optional<StreamRequest>`）。缺省 = 不启用流式通道，编码时整段不出现，与旧消息逐字节一致；旧宿主按「未知字段」忽略。`stream.engineId` 必需，其余缺省取 `StreamRequest` 默认值（`threads=1`、`endpoint` 2400/500/10000）；`kind`（`"zipformer2-ctc"` / `"transducer"` / `"paraformer"`）不在协议层校验，宿主不认识时回 `loaded.streamFallbackReason`。主进程只在宿主 `hello.features` 含 `"stream"` 时才带 `stream`。`setLevel` 字段不变，`partialIntervalMs` 在宿主 `streamActive` 时兼作流式开关（O15 §4.2 d-1，宿主内部语义）。完整约定见 `interface-contract.md` §3。

## 4. 子进程 → 主进程

| type | 字段 | 说明 |
|---|---|---|
| `hello` | `protocol`, `version`, `backends`[...], `gpus`[{`name`,`vramMB`,`api`}] | 握手回复；M1 `backends=["cpu"]`、`gpus=[]` |
| `loaded` | `backend`, `loadMs`, `fallbackReason`? | GPU 失败自动回退时 `backend:"cpu"` 并带原因 |
| `hb` | `seq`, `state`, `rssMB` | IO 线程每 1 s 一次（解码中也发）；`state` ∈ `idle`/`loading`/`decoding`/`paused` |
| `busy` | `jobId`, `kind`, `b16k`, `e16k` | 每次解码**开始前**发；`kind` ∈ `partial`/`final`/`refine`；看门狗按 `samples = e16k − b16k` 算段级超时 |
| `partial` | `jobId`, `id`, `b16k`, `upto16k`, `text`, `tokens`[{`t`,`b`,`e`}], `seq` | 只用于显示；`seq` 本句内从 0 递增；旧宿主可不带 `tokens`（LocalAgreement 退化为按码点比较、无护栏） |
| `final` | `jobId`, `id`, `b16k`, `e16k`, `text`, `lang`, `emotion`, `event`, `words`[{`t`,`b`,`e`,`p`?}], `forcedCut`, `decodeMs`, `pass`, `modelId` | `pass=1` 实时 / `pass=2` 精修；`(jobId,b16k,e16k,pass)` 唯一，主进程幂等处理；`p` 缺省 = 无置信度 |
| `progress` | `jobId`, `done16k`, `decodeMsTotal` | 已终结到的样本；`decodeMsTotal` 供 RTF EWMA |
| `done` | `jobId` | `finish` 或 `refine` 全部完成 |
| `cancelled` | `jobId` | 回应 `cancel` |
| `error` | `jobId`(0 = 宿主级), `code`, `message` | 例：`EngineLoadFailed`(303)、`GpuDeviceLost`(322)、`SpoolReadFailed`(224) |
| `log` | `level`, `text` | 诊断日志，主进程转 `[ASR]` 日志 |
| `hello`（T14 追加字段，A1） | `features`[...]? | 宿主能力；含 `"stream"` 表示支持流式通道。空 / 缺省 = 旧宿主，空时不编码 |
| `loaded`（T14 追加字段，A2） | `streamLoadMs`?, `streamFallbackReason`? | 只在 `load` 带了 `stream` 时出现：加载成功带 `streamLoadMs`（0 也有效），失败或不支持带原因（定稿照常，主进程走基线）。缺省时不编码 |
| `stream`（T14 新增，A3） | `jobId`, `utt`, `b16k`, `upto16k`, `text`, `tokens`[{`t`,`b`,`e`}], `endpoint`, `decodeMs`, `fault`? | 流式显示通道，只用于显示，见 §4.1 |

字段名映射到结构体：`lang` ↔ `FinalSegment.language`；`tokens`/`words` 的 `t`/`b`/`e`/`p` ↔ `Word.text`/`beginMs`/`endMs`/`prob`；`b16k`/`e16k` ↔ `begin16k`/`end16k`；`jobId` ↔ `job`。

### 4.1 `stream`（T14 追加，2026-12；M0 追加 A3）

- 结构体：`proto::StreamMsg { StreamUpdate seg; }`；`StreamUpdate`（`subtitle_types.h`）字段与 JSON 一一对应：`jobId` ↔ `job`、`utt`、`b16k` ↔ `begin16k`、`upto16k`、`text`、`tokens` ↔ `tokens`（`Word`，不传 `p`）、`endpoint`、`decodeMs`、`fault`。`Message` 变体在末尾追加 `StreamMsg`，既有备选顺序不变。
- 必需：`jobId`、`utt`、`b16k`、`upto16k`；其余可选（`text` 空、`tokens` 空、`endpoint=false`、`decodeMs=0`、`fault` 空）。`fault` 只在非空时编码。
- 语义：`text` 为本句累计全文（不是增量）；`utt` 在一次 `open` 内从 0 递增，宿主重启后从 0 重来；`endpoint=true` 表示本句结束。文本不变时宿主至少每 1 s 发一条保活（推进 `upto16k`）；发送节流 200 ms。流式通道不发 `busy`，不参与看门狗段超时。
- `fault`：流式线程在进程内失败时发一次（仍带当前 `utt`/`b16k`/`upto16k`），之后不再发 `stream`；宿主自行回到基线 partial，主进程置本 Job `streamDisabled`（T19）。
- 兼容：旧主进程按「不认识的 type」记日志后忽略（`decode` → `NotSupported`）。`role=refine` 实例不接受（`acceptedByRole`）。
- T16 宿主：hello 声明 `features:["stream"]`；未请求 stream 时 loaded 不含新字段。请求成功时只有 `streamLoadMs`（可为 0）；回退时只有非空 `streamFallbackReason`。宿主回退值如下（优先检查 kind，再创建引擎、加载；完整错误码映射见 `interface-contract.md` §4）：

  | 值 | 触发条件 |
  |---|---|
  | `kind` | 未知或空 kind |
  | `engine` | 未知 engineId、后端未编译、fake 未开 hooks、运行时/符号不可用 |
  | `missing` | 模型未安装/过期、tokens.txt 或模型组件缺失 |
  | `oom` | 可捕获的 bad_alloc 或加载返回 OutOfMemory / GpuOutOfMemory |
  | `load` | 其余配置、模型加载、工厂错误或异常 |

- T16 的 `fault` 使用 `engine` / `reader` / `oom`，同一次 load 后只发一次，不自动重开故障通道。暂停/间隔为 0 时先收尾有文本的句子再停发；SSM 在 streamActive 时一直关闭 partial，fault 后恢复最后一次 setLevel 的间隔。定稿 done 不等待卡住的流式推理，结束宿主时取消并 join；真实 ORT 永久卡住仍需 T19 终止宿主。
- fake 注入沿用 hooks=1 下的 `--fake` / `load.fakeOptions`，带 stream 时按 `stream*` 前缀分发；新增 `streamThrow=N`（第 N 句抛异常）与 `streamLoadFail=CODE`（105 模拟 bad_alloc）。不扩展冻结协议结构。
- 示例：

```
{"type":"stream","jobId":7,"utt":0,"b16k":32000,"upto16k":48000,"text":"今天","tokens":[{"t":"今","b":2010,"e":2200},{"t":"天","b":2200,"e":2400}],"endpoint":false,"decodeMs":3.5}
{"type":"stream","jobId":7,"utt":0,"b16k":32000,"upto16k":64000,"text":"今天天气","tokens":[],"endpoint":true,"decodeMs":4}
{"type":"stream","jobId":7,"utt":1,"b16k":64000,"upto16k":64000,"text":"","tokens":[],"endpoint":false,"decodeMs":0,"fault":"engine exception"}
```

## 5. 典型时序

实时录制：

```
主→子 hello{protocol:2, role:"live"}            子→主 hello{protocol:2, version, backends:["cpu"]}
主→子 load{request, live}                       子→主 hb … loaded{backend:"cpu", loadMs}
主→子 open{jobId:7, spoolPath, resumeFrom16k:0, committed16k:3200, live:true}
主→子 append{jobId:7, committed16k:6400}（每 200 ms）
                                                子→主 busy{kind:"partial", b16k, e16k} → partial{…, seq:0}
                                                子→主 busy{kind:"final", …} → final{pass:1, …} → progress{…}
主→子 splice{jobId:7, at16k}（暂停开始）        子→主 final{forcedCut:true, …}
主→子 setLevel{jobId:7, level:1, threads:1, partialIntervalMs:0}（降级）
主→子 finish{jobId:7, total16k}                 子→主 final … done{jobId:7}
```

崩溃恢复（§7.4）：主进程按 `HostWatchdog::onExit` 的退避计划重启 → `hello → load → open{resumeFrom16k = 最后一个 final 的 end16k}`；同一 `busy` 区间连续两次崩溃/超时 → 毒段，`resumeFrom16k = e16k`。

精修（M2）：`--role=refine` 新实例 → `hello{role:"refine"} → load{Whisper} → refine{segments, prompt}` → 逐句 `final{pass:2}` → `done`；新录制开始时主进程直接 kill。

流式通道（T14 追加，宿主实现见 T16）：

```
主→子 hello{protocol:2, role:"live"}            子→主 hello{protocol:2, version, backends:["cpu"], features:["stream"]}
主→子 load{request{…, stream{…}}, live}         子→主 loaded{backend:"cpu", loadMs, streamLoadMs}
                                                （流式模型加载失败：loaded{…, streamFallbackReason:"load"}，定稿照常）
主→子 open{jobId:7, live:true} / append …       子→主 stream{utt:0, text:"今天", endpoint:false}
                                                子→主 stream{utt:0, text:"今天天气", endpoint:true} → stream{utt:1, …}
                                                子→主 final{pass:1, …}（定稿通道不出 partial）
```

## 6. 看门狗与退出码（§7.3、§7.5）

| 检测 | 阈值（`WatchdogConfig`） | 主进程动作 / 错误码 |
|---|---|---|
| 无 hb | 5 s | kill → 重启，`HostHeartbeatLost`(706) |
| 段级超时（`busy` 后无结果） | `max(10 s, samples/16000 × 3)` | kill → 重启，`HostDecodeTimeout`(707)；同区间第 2 次 → 毒段 `JobPoisonSegment`(611) |
| 加载超时 | 60 s | kill，该模型本次不再重试 |
| 重启耗尽 | 10 min 内 5 次 | L3，`HostRestartExhausted`(708) |

| 子进程退出码 | 含义 | 主进程 |
|---|---|---|
| 0 | 正常（`quit` / stdin EOF） | — |
| 137（`kExitOutOfMemory`） | 捕获 `bad_alloc` 或 Job 内存上限 | `HostOutOfMemory`(709)：第 1 次 L1 重启，第 2 次 L3 |
| `0xC000001D`（崩溃码） / 305 | CPU 指令集不支持 | `HostCpuUnsupported`(710)：本机禁用字幕，不重试 |
| 301 / 303 | 运行时 DLL 缺失 / 模型加载失败 | `unavailable`，不重试 |
| 704 | 协议版本不一致 | 不重试 |
| 其他非 0 / CrashExit | 崩溃 | 退避重启（1/2/4/8/16 s，上限 30 s） |
| `FailedToStart` | 被拦截等 | `HostBlocked`(711) |

## 7. 资源约束（主进程施加）

- 录制中以 `BELOW_NORMAL_PRIORITY_CLASS` 启动，录完 `SetPriorityClass(NORMAL)`（`AsrHostClient::setPriority`）。
- 启动后立即 `AssignProcessToJobObject`（`JobLimits`）：KILL_ON_JOB_CLOSE、DIE_ON_UNHANDLED_EXCEPTION、进程内存 1.5 GB（精修 3 GB）、可选 CPU rate 硬上限。
- 子进程内 `SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX)`。

## 8. 假 ASR（测试注入，§11.1）

两层，都不需要模型：

1. **进程内假引擎**：`subrec-asr --engine=fake --fake=<k=v,...>` 或 `load{request:{engineId:"fake"}, fakeOptions:"..."}`。只有环境变量 `SUBREC_ASR_TEST_HOOKS=1` 时可用（主进程只在自身 `hooksEnabled()` 时设置），否则 `EngineUnknown`(300)。参数（`tools/asr_host/src/engine_fake.h` 为准）：
   `rtf`、`crashAtSeg`、`hangAtSeg`、`hangAll`、`oomAtSeg`、`illegalInstr`、`garbageStdout`、`loadFail`、`partialNoise`、`partialRegress`、`finalDiffers`、`lang`（zh/en/mix）、`refineRtf`、`refineEmpty`、`seed`。输出 final 文本 `"第<id>段"`，按段长均匀生成 token 时间戳。
2. **进程外假宿主**：`subrec-asr-fakehost --script=<path>`，按脚本回放协议，用于 `AsrHostClient`/Runner/看门狗测试。脚本指令（`tools/asr_host/fake_host/fake_host_script.h` 为准）：`expect <type>`、`send <json>`、`reply-hello [n]`、`hb <ms>|off`、`sleep <ms>`、`garbage <text>`、`longline <bytes>`、`exit <code>`、`crash`、`hang`。示例：

```
reply-hello
hb 1000
expect load
send {"type":"loaded","backend":"cpu","loadMs":5}
expect open
send {"type":"busy","jobId":1,"kind":"final","b16k":0,"e16k":16000}
crash
```

主进程测试通过 `AsrHostClientFactory`（`subtitle/host/asr_host_client_factory.h`）把 exePath / 参数指向以上任一种。
