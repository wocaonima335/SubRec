# G1 决议：流式草稿模型选型与分发（2026-12）

> **2026-12-24 用户决定：删除 Paraformer 草稿模型**（原话「删掉旧的草稿模型」）。设置开关、下载条目、许可文本和
> `asr/streamModelId` 已移除；草稿改由定稿模型滚动识别当前句（`asr/draft=rolling`，引擎 `stream_kind="rolling"`）。
> 依据：评测集连续中文语音，草稿错字率 Paraformer 38.5%（断句阈值 500 ms 使草稿每 1.4 s 重开一句；改为 1200 ms 后 10.7%），
> 滚动识别 6.6%，终稿 6.5% → 6.1%。以下内容只作历史记录。

状态：用户已批准（G1，选项 2）。本文由 T22（整合审查）落档，是流式模型选型、分发方式与验收观测项的仓库内依据。
出处（仓库外，只作引用）：`T13-S1-eval-report-G1.md`（S1 评测与选型，§1.3–1.5、§4、§6、§8、§9、§10）、
`SubRec-streaming-plan-schedule-v3.md`（T21–T24 条目、D5/D6/D7/D10）。相关仓库文档：`t21-stream-model.md`（E/F 包实现）、
`interface-contract.md`（A4 `StreamRequest`、§9 诊断字段）、`pseudo-stream-freeze.md`（回退路径冻结）。

## 1. 用户批准原话

> 「批准 G1（选项 2）：选定 streaming-paraformer-bilingual-zh-en-int8，采用按需下载不随包策略，淘汰其余候选（zipformer-ctc-zh 仅存档），记录含终稿 RTF 等 T24 观测项，直接推进 T21 和 T22」

2026-12-16（T23 前，管家转达）：

> 「8个点全部同意」（T22 报告 §10 的 U1–U8；其中 U6 是「按 G1，法务结论出来后、T23 之前定稿」）
>
> 「法务复核为批准。推送也批准」

据此，第 2 节「许可」一行已由「法务复核后、出包前再定」改为**已定稿**（T23 前完成，见下）。

## 2. 决议内容

| 项 | 决议 | 仓库落点（T21 已实现，T22 已核对） |
|---|---|---|
| 选型 | `streaming-paraformer-bilingual-zh-en-int8`（sherpa-onnx 流式 Paraformer，`kind=paraformer`，`greedy_search`，1 线程，末次解码前 `is_final=1`） | `subtitle/models/models.json` 的 `streamModels[0]`，`role:"stream"`；解析时强制 `kind=paraformer`、`num_threads=1`、`is_final=1`、`decoding=greedy_search`，否则丢弃该条目 |
| 分发 | **按需下载，不随包分发**；不预取，打开开关也不自动下载，用户在设置页显式点下载 | 清单只是元数据（随 qrc 进程序）；模型文件只由 `ModelManager` 下载；`packaging/` 未改 |
| 默认 | **默认关闭**（实验开关） | `asr/streamModelId` 缺省 `""`；为空时服务不查询流式条目、`load` 不带 `stream`，行为等同基线（F1/F17） |
| 下载地址 | **锁定 HF commit `8e40c43232a1c5c66c82111efc5820d3accca11b`**（不用 `resolve/main`）；镜像 hf-mirror.com 同路径同 commit | 三个文件（`encoder.int8.onnx` 165462184 B、`decoder.int8.onnx` 71664561 B、`tokens.txt` 75756 B）的 URL 均为 `…/resolve/8e40c432…/<file>`；逐文件校验大小和 SHA256 |
| 许可 | **已定稿（2026-12-16，法务复核已批准）**：Apache-2.0（HF 导出包卡片）与 FunASR Model Open Source License v1.1（上游权重）**同时遵守**。保留按需下载方式：下载前展示两份原文和署名，用户接受后才下载；接受记录绑定「版本:MODEL_LICENSE 摘要」，原文变化须重新接受。模型不随包、ONNX 不修改、保留模型名、对外评测措辞客观（MODEL_LICENSE 4.2），每次发布前比对 MODEL_LICENSE 的 SHA256（第 6 条可单方修订）。若要随包分发，需要另做决定 | `license.version=1.1`、`license.sha256=7dba975a…`（仅指 MODEL_LICENSE）、`FunASR-MODEL_LICENSE.txt` 进 qrc；未接受 → `engineRequestFor` 返回空 → 不带 `stream`。第三方声明：`THIRD_PARTY_LICENSES.md` §8 的表格行与「Streaming draft model」记录（来源、许可与链接、文件哈希、署名、NOTICE 说明、法务批准记录） |
| 其余候选 | **淘汰** `zipformer-bi-2023`、`zipformer-small-ctc-zh`；`streaming-zipformer-ctc-zh-int8-2025-06-30` **仅存档**（纯中文后备方案 B，不登记模型条目、不核对许可、不补测） | `models.json` 只有一个流式条目 |
| 止损 | D6 本次不触发。法务复核已批准，T13 §4.2 的「法务否定」分支不再适用；以后若 MODEL_LICENSE 发生修订（SHA256 不再是 `7dba975a…`），回到 G1 讨论 | — |

T13 的已知限制（写进产品说明）：中英混说时实时草稿准确度较低，最终字幕以句末定稿（SenseVoice）为准；该模型不给时间戳，
显示按「最后一个字浅色」退化（`interface-contract.md` §8）。

## 3. T24 必报观测项

| # | 观测项 | 口径 / 来源 | S1 参考值（PC3，T13） | 跟踪触发条件（T13 §10） |
|---|---|---|---|---|
| 1 | **含 SenseVoice 终稿的总 RTF** | 流式 RTF（`stream.decodeMs` 汇总 / 音频时长）+ 定稿 RTF；并发运行下实测，不用串行相加 | 0.2163（=流式 0.1275 + 终稿 0.0887，串行）；基线伪流式 0.2772 | 并发下 >0.3 |
| 2 | **streamLagMaxSec**（及分布） | `ServiceDiagnostics::streamLagMaxSec`，AutoTest `[SubDiag:stream] streamLagMax=` | 推算 0.1–1.2 s（未实测） | >2 s |
| 3 | **L0↔L1 切换次数** | `[SubDiag:finish] level … reason=` 日志计数，分原因（`streamLag` / `lag` / `rtf` / `sysCpu`） | — | 30 分钟内往返 >2 次 |
| 4 | **宿主 CPU 占用** | 双通道 vs 基线，`hostCpuCores` 与 `sysCpu`；记录 PC3 CPU 型号与核数 | — | 高于基线 |
| 5 | streamFallbackReason 分布 | AutoTest `streamFallbackReason=`；取值见 `interface-contract.md` §9 | — | 出现非预期原因 |
| 6 | streamKills | AutoTest `streamKills=`（每 Job ≤1） | — | >0 时附日志分析（区分真卡死与慢机，见 T22 报告 T22-05） |
| 7 | 补充 | streamN、streamRevisions（S1 为 0）、积压跳跃次数（宿主日志）、墙钟首字延迟 P90、RSS（<1.5 GB）、CER_disp 三栏 + MER/中文字错误率、rec→L3 次数 | — | 首字 P90 >1 s；CER 全部 >15% 或混说 >25% |

## 4. 出包前（T23）待办

1. ~~法务复核结论回填本文第 2 节「许可」一行~~ **已完成（2026-12-16）**。`models.json` 的 `license` 字段（名称、版本 1.1、MODEL_LICENSE SHA256、两条链接、署名）
   与许可页文案已经符合定稿内容，**不需要改动**。
2. 第三方声明：~~`THIRD_PARTY_LICENSES.md` 补 Paraformer 条目~~ **已完成**（§8 表格行与「Streaming draft model」记录，T22-08 关闭）。
   打包材料 `packaging/installer/NOTICE.txt` 与 `packaging/licenses/asr/NOTICE.txt` 仍只写「SenseVoice 不随包」。这两份要补一行流式 Paraformer 说明，
   属于打包配置改动，**待另行批准**后在正式发布前完成（`THIRD_PARTY_LICENSES.md` §5 第 11 条）。内部测试包（T23/T24）不受影响。
3. 核对出包产物不含任何流式模型文件；`asr/streamModelId` 为空时行为与基线一致（v3 T23 验收；逐项见 `t23-release-checklist.md` P1–P8）。
