# AI 字幕：工作包拆分（M0 之后）

依据：`design-live-v2.md` §10.4（工作包、依赖与并行）、§11（测试方案）；用户已批准 D1–D35 全部按推荐执行；D13 暂时只用 PC3。
负责方只有两种：**Codex 终端**、**ZCode 终端**。每个模块只归一方；不归自己的文件不改（需要改别人的头文件 → 提给对方，双方同意后由 M0 头文件的维护规则处理，见 §4）。

## 1. 模块 → 负责方（一模块一方）

| 包 | 模块 / 文件（独占路径） | 负责方 | 里程碑 |
|---|---|---|---|
| M0 | `subtitle/*.h`、`subtitle/*/*.h`（接口冻结）、`subtitle/**/CMakeLists.txt` 骨架、`subtitle/m0_check/`、`tools/asr_host/` 骨架、本目录文档 | 已完成 | M0 |
| A | AudioTap `subtitle/tap/audio_tap.cpp`；MonoResampler16k、PcmSpool、IngestWorker `subtitle/audio/*.cpp`（替换 `audio_stubs.cpp`）；`tests/subtitle_tap`、`tests/subtitle_audio` | Codex 终端 | M1 |
| B | TextNormalizer、HallucinationFilter、CueBuilder、SubtitleWriters `subtitle/core/{text_normalizer,hallucination_filter,cue_builder,subtitle_writers}.cpp`（替换 `core_stubs.cpp`）；`tests/subtitle_core` | Codex 终端 | M1 |
| K | Glossary、EventTags、ItnExtra `subtitle/core/{glossary,event_tags,itn_extra}.cpp`（替换 `rules_extra_stubs.cpp`）；`tests/subtitle_rules` | ZCode 终端 | M2/M3 |
| H | LocalAgreement、SentenceFixer、SubtitleDocument、SubtitleMerger `subtitle/live/{local_agreement,sentence_fixer,subtitle_merger}.cpp`（替换 `merger_stubs.cpp`）；`tests/subtitle_live` 中 H 的用例 | Codex 终端 | M1 |
| W | DegradeController、HostWatchdog `subtitle/live/{degrade_controller,host_watchdog}.cpp`（替换 `degrade_watchdog_stubs.cpp`）；`tests/subtitle_live` 中 W 的用例 | Codex 终端 | M1 |
| C | subrec-asr 全部：`tools/asr_host/**`（协议 IO、SpoolTailReader、段状态机、partial 调度、sherpa 引擎、假引擎、父进程看门、fake 宿主）；**协议编解码 `subtitle/host/asr_protocol.cpp`**；`packaging/asr/**`；`tests/asr_host` | ZCode 终端 | M1（Whisper 引擎 M2） |
| S0 | PC3 Spike：MSVC 宿主原型跑 SenseVoice + Silero VAD 尾随增长中的 WAV，测 RTF/partial 成本/RSS/启动耗时 | ZCode 终端 | M1 前 |
| D | AsrHostClient + 工厂 `subtitle/host/asr_host_client.cpp`；SubtitleService、SubtitleJobRunner `subtitle/service/{subtitle_service,subtitle_job_runner}.cpp`（替换 `service_stubs.cpp`）；`tests/subtitle_host`、`tests/subtitle_service` | Codex 终端 | M1 |
| R | RefineScheduler `subtitle/service/refine_scheduler.cpp`；`tests/subtitle_refine` | Codex 终端 | M2 |
| E | ModelManager `subtitle/models/**`、`models.json`；`tests/subtitle_models` | ZCode 终端 | M1 |
| F | UI：`ui/backend/subtitle_*` 转发（U8）、`currentLine`/降级提示、悬浮条当前句、设置项 `ui/qml/**` 新文件、`FloatingBar.qml` 局部 | ZCode 终端 | M1 |
| G | 集成挂接点 I1–I10（录制主链路热点文件，唯一允许改录制代码的包）、`tests/subtitle_pipeline`、AutoTest 场景、CI（I7） | Codex 终端 | M1 末 |

说明：
- K 在设计 §10.4 写「Codex 或 ZCode」，这里定为 ZCode，以便与 Codex 主线并行。
- 协议编解码 `asr_protocol.cpp` 两边共用，定为 C（ZCode）独占：宿主最先需要它；D 只使用，不改。
- 同一 `CMakeLists.txt` 里有两个包的文件时（`core/`：B、K；`live/`：H、W；`service/`：D、R），文件头注释写明维护方，另一方只改自己那几行。

## 2. 依赖顺序

```
M0（完成）
 ├─ Codex 主线：A ─▶ B ─▶ H ─▶ W ─▶ D ─▶ G ─▶ PC3 验收
 │                       （H 需要 B 的 normalize/cue 实现才能跑真实用例；H 的单测可先对桩写）
 │                                     （D 需要 H、W；需要 C 的 fake 宿主或 fake 引擎）
 │                                                          R（M2：需要 D、C 的 refine 命令与 Whisper 引擎）
 └─ ZCode 主线：S0 ─▶ C（先交付：协议编解码 + fake 引擎 + fake 宿主）─▶ E ─▶ F ─▶ K（M2）
交汇点：M0 头文件；docs/subtitle/ipc-protocol.md；fake 宿主脚本格式与 --fake 参数（tools/asr_host/fake_host/fake_host_script.h、tools/asr_host/src/engine_fake.h）。
```

关键时间约束：**C 的「协议编解码 + 假引擎 + fake 宿主」必须早于 D 开始联调**；ZCode 应在 S0 之后优先交付这三项（不依赖 sherpa），再做 sherpa 引擎。

## 3. 验收用例（每包合入前必须通过）

所有包共同要求：
- 本仓库默认配置（`SUBREC_BUILD_SUBTITLE=OFF`）下 `appSubRec` 构建与行为不变；G 之前任何包不得改录制主链路文件。
- `-DSUBREC_BUILD_SUBTITLE=ON` 时 `subtitle_header_check_pure` / `subtitle_header_check_qt`（每个公共头单独编译）与 `subtitle_m0_link_check` 通过；新增公共头自动纳入检查（`m0_check/CMakeLists.txt` 用 GLOB，Qt 头需登记到列表）。
- 新测试放 `tests/subtitle_*`，按 `cmake/SubRecTests.cmake` 规则：不带 `device` 标签即自动 `ci`；需要真实模型的加 `needs_asr_model`（只在 PC3 跑）。CI 测试不解码 MP4，音频一律合成或读 WAV。

| 包 | 验收用例（CI，除注明外不需要模型） |
|---|---|
| A | SPSC 压力（生产者 10⁶ 块、消费者随机延迟）无丢失/重复，环满丢最新并计数；`maxPushNs` 统计；splice 在暂停开始与恢复两个方向都带出；暂停后无新块时 `spliceRequested()` 被 IngestWorker 上报为 `committed16k`；FIR 冲激位置误差 ≤ 1 个 16k 样本；pts 空洞补零且 `gaps/gapSamples` 正确；`publish` 单调且 ≤ 已写；spool 往返（写→读 WAV 头与样本）；磁盘写失败 → `lastError` 且继续消费 tap |
| B | golden SRT/VTT（BOM、CRLF、空文本跳过、>99 小时）；码点/有效字符计数；规整去 `<\|...\|>` 标签与语气词；幻觉黑名单/重复/字速；CueBuilder 硬边界不跨越、标点/字数/时长切分；`resolveOverlaps` 单调；`writeFileAtomic` 中途失败时原文件完好 |
| K | 词表拼音近似替换的命中与不误替换样例；`glossaryMiss`；prompt 长度截断；事件标签映射（未知事件不加标签）；ITN 规则为空时原样返回 |
| H | **LocalAgreement**（表驱动）：n=2/n=3 确认时机；300 ms 护栏；标点随前 token 确认；改口不回退且 `regressions`+1；splice/新段/final 后重置；`freeze()` 后不增长；`mismatchAgainst` 编辑距离；无 tokens 兼容路径。**Merger/Document**：final 幂等、乱序/重复 final、resume 后编号连续、`shouldFlushPart` 节流、`resumeFromPart` 往返、`flushPart` 中途失败原 `.srt.part` 完好；临时 cue（开关开：≥ 3 s 且以句中标点结尾才写，final 替换，幻觉时删除；开关关：永不出现）。**SentenceFixer**：可修订窗口只改最近 2 条；跨句合并的间隔/字数边界；录完模式全篇可修订；`acceptRefined` 对 UserEdited 返回 false |
| W | **DegradeController**：注入 `LoadSample` 序列逐条验证 §6.3 每条迁移、持续时间、迟滞、10 s 最小间隔；录制健康信号立即触发 L3；L3 不自动回升；`forceLevel`。**HostWatchdog**（ManualClock）：hb 5 s 超时、按 RTF 3 的段超时、加载 60 s 超时、退避 1/2/4/8/16 s（上限 30 s）、10 分钟 5 次耗尽、同区间两次 → poison、GPU 后端崩溃 → forceCpu、不重试退出码 |
| C | 协议 `encode`/`decode` 对每种消息往返；超长行、非 JSON、未知 type（NotSupported）、缺必需字段（HostProtocolError）；`--fake` 参数解析与所有故障注入（crashAtSeg/hangAtSeg/hangAll/oomAtSeg/illegalInstr/garbageStdout/loadFail/partialNoise/partialRegress/finalDiffers/lang/refineEmpty）；fake 宿主脚本回放；合成 WAV + fake 引擎：splice 强制封口、maxSegment 强切、resumeFrom16k 续识别、`setLevel` 关 partial；stdout 重定向后协议不被污染。`needs_asr_model`（PC3）：真实 SenseVoice 尾随增长 WAV 的关键词与 RTF |
| S0 | PC3 手工报告：RTF（1 线程、BELOW_NORMAL）、partial 成本、RSS/PeakProcessMemoryUsed、启动与加载耗时、Silero v4/v6 A/B |
| D | fake 宿主回放：握手版本不匹配、行超长、非 JSON；`exited(crashed)` → 重启计划；Job Object 赋值成功且父进程退出后子进程被杀（Windows）；**Service**（fake 引擎 + 合成 tap）：rtf=0.1 时 final 按时到达、停止后定稿；rtf=0.8 → L1、rtf=1.5 → L2/L3 且停止后补完 SRT 完整；crashAtSeg=3 → 自动恢复且无重复无遗漏；hangAtSeg=3 → 段超时恢复；连续 crashAtSeg → poison 只缺该段；oomAtSeg → L1 再 L3；illegalInstr → unavailable 不重试；`endRecording(false)` 不写 `.srt`；`shutdown` 超时 → incomplete；属性 `currentLine` 节流 ≤ 4 Hz |
| R | 路由（zh 低 ASCII 跳过、en/混说送精修、`refineAll`、热词缺失）；逐句替换按 segmentId 不重复不漏；refineEmpty → 615；UserEdited → 613；整篇 `.srt` 被编辑不覆盖；`interrupt()`/`resume()` 断点续跑（614）；精修实例崩溃退避、耗尽 → 712 且初稿完好 |
| E | 本地 `QTcpServer` 模拟 Range 续传、断线、哈希错、镜像切换；许可确认；删除；`engineRequestFor`；属性/方法名与 `ui/backend/model_catalog.cpp` 反射约定一致 |
| F | `tests/ui`：SubtitleView 转发新属性、降级徽标文案、悬浮条当前句受设置开关控制、暂停时清空 |
| G | `tests/subtitle_pipeline`：真实 `FFAEncoderThread` + 假 muxer + 假宿主，cue 起点误差 ≤ 30 ms、不跨拼接点、暂停开始后 ≤ 1 s 出 final；宿主挂起时编码线程吞吐变化 < 5 %；AutoTest `record_seconds_subtitle_live`；PC3 上 §5.4 L-R1–L-R9、L-T1–L-T4、L-Q1/L-Q2 |

## 4. 接口变更规则

- M0 头文件（`subtitle/` 下全部 `.h`）冻结：公共签名、结构体字段语义、错误码数值、协议字段只追加不修改；追加也要双方同意，并同步 `design-live-v2.md` §10 与本目录文档。
- 头文件中标「私有成员归实现方，可自由调整」的 `private:` 部分不受冻结约束。
- `tools/asr_host/src/` 下除 `engine_fake.h`（参数名）与 `tools/asr_host/fake_host/fake_host_script.h`（脚本格式）外，均为 C 包内部接口，ZCode 可自行调整。
- 桩文件（`*_stubs.cpp`）由对应包实现时删除并拆分为同名 `.cpp`，同时更新本子目录 `CMakeLists.txt` 中自己的行。

## 5. 本地检查命令

```
# subtitle 独立构建（无 FFmpeg；有 Qt6 Core 时同时构建并检查 Qt 目标）
cmake -S subtitle -B build-subtitle -G Ninja && cmake --build build-subtitle && ctest --test-dir build-subtitle
# 仓库内（Windows，与主程序同配置；ON 时同时编译 tools/asr_host）
cmake --preset windows-mingw-release -DSUBREC_BUILD_SUBTITLE=ON && cmake --build build/windows-mingw-release --target subtitle_m0_link_check subtitle_header_check_pure subtitle_header_check_qt subrec-asr subrec-asr-fakehost
# 识别子进程独立构建（MSVC 或任意 C++17 编译器）
cmake -S tools/asr_host -B build-asr && cmake --build build-asr
```

Windows CI：`.github/workflows/windows-build.yml` 的 build job 在「Configure tests」加 `-DSUBREC_BUILD_SUBTITLE=ON`，
随后单独一步编译全部字幕目标（含 Qt 目标 `subtitle_host` / `subtitle_service` / `subtitle_models` 与 `subrec-asr`、`subrec-asr-fakehost`）
并跑 `subtitle_m0_link_check`。不下载模型，打包用的 `build/ci-new-ui` 不打开该开关，安装包与发布产物不变。

## 6. 已定决定（M0 收尾，用户已批准）

1. **识别子进程源码目录 = `tools/asr_host/`**（原 `asr/`，已 `git mv` 保留历史）。安装目录名仍叫 `asr/`，运行时路径仍是
   `{app}\asr\subrec-asr.exe`（`DefaultAsrHostClientFactory`、`ErrorCode::HostMissing` 的注释说的是安装路径，不变）。
   顶层 `SUBREC_BUILD_SUBTITLE=ON` 时 `add_subdirectory(subtitle)` 之后再 `add_subdirectory(tools/asr_host)`，用主程序工具链做编译检查；
   `tools/asr_host` 仍可 `cmake -S tools/asr_host` 独立配置（发布宿主按 D12 用 MSVC）。appSubRec 不链接、不复制宿主（I5 归 G）。
2. **协议编解码 = `subtitle/host/asr_protocol.h` + `subtitle/host/asr_protocol.cpp`**，归 ZCode 终端的工作包 C 独占；
   主进程经 `subtitle_protocol` 目标使用，宿主直接编译同一个 `.cpp`；D 只使用，不改。
3. **假引擎解锁 = 子进程环境变量 `SUBREC_ASR_TEST_HOOKS=1`**；未设置时 `engineId=fake` → `EngineUnknown`(300)。
   主进程只在自身 `hooksEnabled()` 时给子进程设置该变量（见 `ipc-protocol.md` §8、`tools/asr_host/src/engine_fake.h`）。
4. **「M0 补齐」成员全部保留**，按冻结接口对待：`HostWatchdog::onProcessStarted/setBackend/resetForJob`；
   `SubtitleDocument::hardBoundaries16k/setSentenceState/setRefineTotal`；`SubtitleMerger::setLiveConfig/onSplice/onHostRestarted`；
   `SubtitleJobRunner::setLiveConfig/restoreLive` 与信号 `currentSplitChanged`。
5. **包 K（Glossary / EventTags / ItnExtra）维持 ZCode 终端**（见 §1 说明）。

## 7. M0 追加记录（2026-12，流式双通道方案 C）

1. **§10 接口约定迁入仓库**（用户批准）：`design-live-v2.md` §10 原文与此后的全部追加改由 `docs/subtitle/interface-contract.md`
   维护，以仓库版本为准。§4 第 1 条「同步 `design-live-v2.md` §10」此后即指同步 `interface-contract.md`。
2. **G2 追认 rec 误判修复 1aef1cd**（本仓库等价提交 `c7f6484`）对冻结头文件的追加，并入 M0 基线：`degrade_controller.h`
   `tick(LoadSample, RecordingHealthDecision)` 重载与私有 `tickImpl`；`subtitle_job_runner.h` / `subtitle_service.h` 的带
   `RecordingEvidence` 重载；新头文件 `subtitle/live/recording_health.h`。明细见 `interface-contract.md` §1.2。
3. **T14 / WP-3.1 落地 A1–A9**（G0 预批）及两处附带追加（G2 批准：`subtitle_types.h` 补 `<optional>`、`subtitle_metatypes.h`
   补 `StreamUpdate` 元类型）。全部是纯追加，既有成员、签名、默认值、语义不变；protocol 仍为 2。定稿决策、类型、默认值、
   JSON 示例与各项提供方 / 使用方见 `interface-contract.md` §0、§2–§9；协议字段见 `ipc-protocol.md` §3、§4、§4.1。
4. T14 后续包（v3 WBS）：T16 C2 宿主流式线程（A1–A3）、T17 H `onStream`（A8）、T18 AutoTest 诊断（A9）、
   T19 D runner/client（A1–A4、A7）、T20 W 降级（A5、A6）、T21 E/F 模型条目与设置（A4 `StreamRequest`）。
   `IStreamEngine` 属 C 包内部接口（`tools/asr_host/src/`，不冻结），由 T15 提供，T14 不涉及。
5. **G1 决议**（用户批准，选项 2）：流式草稿模型选定 `streaming-paraformer-bilingual-zh-en-int8`，按需下载、不随包、默认关闭，
   下载地址锁定 HF commit `8e40c432…`，许可已定稿（2026-12-16 法务复核批准，见 `THIRD_PARTY_LICENSES.md` §8），其余候选淘汰（zipformer-ctc-zh 仅存档），
   T24 必报观测项见 `g1-stream-model-decision.md`。
6. **伪流式回退路径冻结**（T02，T22 合入本分支）：冻结范围、规则与 187 项回归清单见 `pseudo-stream-freeze.md`。
7. **T22 整合审查**：冻结头文件在 `89902bd..f4716ee` 内只有 A1–A9 与两处附带追加；T16–T21 落地后的契约更新与
   F1–F17 用例对照见 `interface-contract.md`（开头说明、§5、§6、§9、§10、§12、§13）。
8. **T23 前准备**（2026-12-16）：出包检查清单见 `t23-release-checklist.md`（内部测试包；push 与手动触发 CI 需 D2）；
   T24 的 F8 观测埋点接口约定见 `t24-f8-observation.md`（只记录，不改 F8 判据与降级规则 / 数值，不改冻结头文件；实现交 Codex）。

### 7.1 OBS 对齐版分阶段实施计划（P0–P6）

本节续记 OBS 对齐版，依据仓库外 `SubRec-obs-aligned-design.md` §6.1、§7。接口见 `interface-contract.md` §1.5、§14–§17（A10–A13）。
**P0 只追加两份契约文档**；P1 起的文件和用例均为后续计划，各阶段可独立编译、验收。冻结条件见 §7.2，单测见 §7.3，用户批准项见 §7.4。

| 阶段 | 目标 | 改动范围 | AI 工时 |
|---|---|---|---|
| **P0 批准与契约** | 记录 D1–D5、A10–A13 及分阶段验收 | 仅 `docs/subtitle/interface-contract.md`、`docs/subtitle/work-packages.md` | 1.5 h |
| **P1 音频旁路 + 运行时骨架** | `AudioTap` 追加消费者 API；`IAsrBackend`、时间轴、归档 / 终稿接口、`LiveAsrWorker` 与测试双 `FakeAsrBackend` | `subtitle/tap/audio_tap.h/.cpp`；新增 `subtitle/runtime/` 及构建目标，`subtitle/CMakeLists.txt` 接入 `runtime` 与 `subtitle_pure`；`tests/subtitle_runtime/`、`tests/subtitle_tap/tap_tests.cpp` | 10 h |
| **P2 C ABI DLL + 动态加载** | `subrec_asr_capi.h/.cpp`、任意工具链可构建的 `subrec_asr_engine_fake`、`AsrEngineLibrary`、`InProcessDllBackend` | `tools/asr_host/capi/`、`tools/asr_host/CMakeLists.txt`；`subtitle/runtime/asr_engine_library.*`、`inprocess_dll_backend.*`；`tests/subtitle_runtime/capi_loader_tests.cpp`、`tests/asr_host/test_capi.cpp` | 12 h |
| **P3 会话 + 服务接入** | 接入 `SubtitleSession`；`SubtitleService` 按 `asr/pipeline` 分流；工厂注入、诊断、AutoTest | `subtitle/service/subtitle_session.*`、`subtitle_service.h/.cpp`（公共接口只追加 `setBackendFactory(AsrBackendFactory*)`）、`subtitle_metatypes.h`（`AsrResult`）、`subtitle_diagnostics.h`（lag/drop/rtf）、`subtitle/m0_check/CMakeLists.txt`（Qt 列表）、`main.cpp`、`capture/autotest_subtitle.h`；`tests/subtitle_service/session_tests.cpp`、`tests/subtitle_pipeline/pipeline_tests.cpp` | 12 h |
| **P4 真引擎 + CI / 打包** | MSVC 构建 sherpa 版 `subrec_asr_engine.dll`，组装 `asr/` 并合入 AutoTest 包，增加 PC3 模型用例 | `tools/asr_host/capi/subrec_asr_capi.cpp`、`.github/workflows/windows-build.yml`、`packaging/asr/` 下的 `manifest.json`、`assemble.py`、`test_asr.py`、`README.md`；`packaging/installer/` 下的 `package.py`、`test_package.py` | 7 h |
| **P5 解冻删除（另需书面批准）** | 按批准范围删除 L0–L4、rec 证据链、`IngestWorker`、`SubtitleJobRunner`；移除 legacy 开关或改作子进程后端入口 | 设计 §5.2–§5.3 对应源码、冻结头、测试与 `m0_check/link_check.cpp` 的已删桩调用；`pseudo-stream-freeze.md` 追加解冻记录 | 6 h |
| **P6 PC3 对照测试工具** | 日志解析、判定与矩阵驱动；新增 `[SubDiag:obs]`（lag/drop/rtf/backlog，1 Hz） | `tools/subtitle_eval/obs_gap_eval.py`、`tools/run_obs_shortfall_matrix.ps1` 及诊断输出 | 6 h |

关键路径 **P1 → P2 → P3 → P4**（约 41 h）；P6 可与 P4 并行。先用同一 PC3、同一 AutoTest 包对照无字幕、`obs`、`legacy` 三组，
再决定是否批准 P5，**不是按编号先删再测**。合计 54.5 h，含 30% 余量约 71 h；估算含 AI 编码、本地编译与单测迭代，不含 CI 排队和用户评审等待。

### 7.2 OBS 对齐版与现行伪流式冻结的并存关系

1. **P1–P4 只新增、不删除**。P3 起 `SubtitleService` 用 `asr/pipeline=obs|legacy` 选择链路，默认 `obs`。
   `obs` 从一开始就不依赖 spool、JSON 行协议、L0–L4、rec 证据链或宿主重启；`legacy` 保留现行子进程链路作为回退和对照组，
   不等同于 `IAsrBackend` 预留的 `ChildProcessBackend`。新链路的阈值、UI 映射不回写旧链路。
2. **M0 头文件冻结仍有效**（§4）。D2 批准 `audio_tap.h` 只追加 A10；生产者签名、行为与既有字段语义不变。
   其余冻结头追加与新增头按 §4、`interface-contract.md` §1.4 办理；不改既有错误码、协议字段及 protocol 2。
3. **行为冻结仍有效**（`pseudo-stream-freeze.md` §1–§2）。不改 legacy 的 partial、LocalAgreement、R1、降级 / 看门狗判定、阈值或现有 `[SubDiag:*]` 格式；
   不改、不删清单测试与断言。并存期 **187 项伪流式回归清单持续可跑且须全绿**；触及冻结文件的变更须附 ctest 结果并注明「伪流式回归清单全绿」。
4. **P0 没有批准 P5**。删除旧路径须满足 `pseudo-stream-freeze.md` §1.3 所列 O14 c.1 的 P1–P6 前提（非本节实施阶段）与 v3 G3（D10），
   在 PC3 对照后另获用户书面批准，列明行为、原因、受影响清单项和测试调整，再同步解冻记录。未获批准前保留旧路径及其回归用例。

### 7.3 OBS 对齐版验收单测约定

沿用 §3、§5。P1–P3 纯 C++ / Qt 单测在 Linux 本地（`cmake -S subtitle`、`cmake -S tools/asr_host` 对应独立构建）和 CI `build`（MinGW）验证；
新增无模型 ctest 标 `ci`，用合成音频 / WAV、假后端或假 DLL，不解码 MP4。P4 真引擎走 CI `asr-msvc`，`needs_asr_model` 仅在 PC3 手动跑。
以下为各阶段计划新增的用例名与合入检查，不是 P0 已执行的测试结果。

| 阶段 / 范围 | 验收单测 / 检查 |
|---|---|
| P0 文档 | 核对 A10–A13、D1–D5 和 P0–P6；无代码或构建变更，不影响 `subtitle_header_check_pure` |
| P1 tap / 时间轴 | `tap_backlog_counts_unreleased`、`tap_drop_oldest_keeps_latest_and_flags_splice`、`tap_producer_waitfree_unchanged`（沿用 `maxPushNs`）、`timeline_pause_boundaries_monotonic` |
| P1 worker 送样 / 丢旧 | `worker_feeds_contiguous_16k`、`worker_gap_fill_zero`、`worker_lag_drop_oldest_marks_boundary`、`worker_archive_receives_full_audio_before_drop`、`worker_splice_forwards_boundary`、`worker_tap_emergency_drop` |
| P1 worker 收尾 / 失败 | `worker_eof_flushes_backend`、`worker_abort_skips_flush`、`worker_backend_failure_reports_once_and_keeps_draining` |
| P2 加载与往返 | `capi_version_mismatch_is_302`、`capi_missing_dll_is_301`、`capi_missing_symbol_is_302`、`inproc_backend_roundtrip_fake_dll`（主程序工具链加载假 DLL：Linux `dlopen` / CI MinGW `LoadLibraryExW`）、`capi_utf8_model_path` |
| P2 ABI 边界 | `capi_buffer_too_small_keeps_result_queued`、`capi_exception_becomes_status`（假引擎注入异常）、`capi_bad_alloc_is_105`、`capi_cancel_from_other_thread` |
| P3 会话 / 分流 | `session_final_to_srt_part_throttled`、`session_finalize_writes_srt_atomically`、`session_boundary_blocks_cue_crossing`、`session_backend_open_failure_sets_unavailable`、`session_dropped_ranges_logged`、`service_pipeline_switch_obs_legacy`；legacy 187 项全绿 |
| P3 pipeline | `obs_cue_start_error_le_30ms`（起点误差 ≤ 30 ms）、`obs_no_cue_crosses_splice`、`obs_final_within_1s_after_pause`（暂停后 ≤ 1 s 出 final）、`obs_encoder_throughput_unaffected_by_slow_backend`（编码吞吐变化 < 5%，同 §3 G） |
| P4 真引擎 / 出包 | `asr-msvc` 的 `test_capi` 全绿；PC3 `capi_sensevoice_growing_wav_keywords_rtf`（`needs_asr_model`）；`python3 packaging/asr/test_asr.py`、`python3 packaging/installer/test_package.py`；AutoTest `record_seconds_subtitle_live` 在 `obs` 路径生成 `.srt` |
| P5 解冻后 | 全量 ctest 零新增失败；`subtitle_header_check_pure`、`subtitle_header_check_qt`、`subtitle_m0_link_check` 全部通过 |
| P6 工具 | 用离线样例日志自测解析与判定脚本 |

### 7.4 OBS 对齐版已批准决策（2026-12-19）

以下 D1–D5 仅指 `SubRec-obs-aligned-design.md` §7，不替代此前同号决议或 CI / 发布授权。

| 决策 | 用户批准的选项 |
|---|---|
| **D1=A** | 自有 MSVC x64 `/MT` 纯 C ABI DLL `subrec_asr_engine.dll`，MinGW 主程序同进程动态加载。 |
| **D2=A** | P1–P4 新旧并存，默认 `obs`、可选 `legacy`；批准 `audio_tap.h` 只追加消费者方法和统计字段（A10）。PC3 对照后另批 P5。 |
| **D3=A** | 测试包 `asr/` 暂同时包含 `subrec_asr_engine.dll` 与 `subrec-asr.exe`，白名单追加 DLL；正式包仍不带 `asr/`，P5 后再移除 exe。 |
| **D4=A** | 保留全部冻结 UI 属性名及入口。OBS 路径 `degradeLevel` 只取 0（正常）/4（失败）；丢旧时 `state` 短暂为 `"lagging"`，`degradeReason` 为「识别跟不上，已跳过部分音频」；`restoreLive` 空操作，`refineState` 恒空，保留 `lagSeconds`。 |
| **D5=B** | DLL 支持流式草稿，沿用 §7 第 5 条 G1 模型和 `asr/streamModelId`，按需下载、默认关闭；关闭时仅 SenseVoice + VAD 段定稿。丢旧初值 `maxLagMs=8000`、`keepMs=2000`，PC3 校准。 |
