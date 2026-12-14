# G1 决议：流式草稿模型选型与分发（2026-12）

状态：用户已批准（G1，选项 2）。本文由 T22（整合审查）落档，是流式模型选型、分发方式与验收观测项的仓库内依据。
出处（仓库外，只作引用）：`T13-S1-eval-report-G1.md`（S1 评测与选型，§1.3–1.5、§4、§6、§8、§9、§10）、
`SubRec-streaming-plan-schedule-v3.md`（T21–T24 条目、D5/D6/D7/D10）。相关仓库文档：`t21-stream-model.md`（E/F 包实现）、
`interface-contract.md`（A4 `StreamRequest`、§9 诊断字段）、`pseudo-stream-freeze.md`（回退路径冻结）。

## 1. 用户批准原话

> 「批准 G1（选项 2）：选定 streaming-paraformer-bilingual-zh-en-int8，采用按需下载不随包策略，淘汰其余候选（zipformer-ctc-zh 仅存档），记录含终稿 RTF 等 T24 观测项，直接推进 T21 和 T22」

## 2. 决议内容

| 项 | 决议 | 仓库落点（T21 已实现，T22 已核对） |
|---|---|---|
| 选型 | `streaming-paraformer-bilingual-zh-en-int8`（sherpa-onnx 流式 Paraformer，`kind=paraformer`，`greedy_search`，1 线程，末次解码前 `is_final=1`） | `subtitle/models/models.json` 的 `streamModels[0]`，`role:"stream"`；解析时强制 `kind=paraformer`、`num_threads=1`、`is_final=1`、`decoding=greedy_search`，否则丢弃该条目 |
| 分发 | **按需下载，不随包分发**；不预取，打开开关也不自动下载，用户在设置页显式点下载 | 清单只是元数据（随 qrc 进程序）；模型文件只由 `ModelManager` 下载；`packaging/` 未改 |
| 默认 | **默认关闭**（实验开关） | `asr/streamModelId` 缺省 `""`；为空时服务不查询流式条目、`load` 不带 `stream`，行为等同基线（F1/F17） |
| 下载地址 | **锁定 HF commit `8e40c43232a1c5c66c82111efc5820d3accca11b`**（不用 `resolve/main`）；镜像 hf-mirror.com 同路径同 commit | 三个文件（`encoder.int8.onnx` 165462184 B、`decoder.int8.onnx` 71664561 B、`tokens.txt` 75756 B）的 URL 均为 `…/resolve/8e40c432…/<file>`；逐文件校验大小和 SHA256 |
| 许可 | 现阶段：下载前展示 Apache-2.0 与 FunASR MODEL_LICENSE v1.1 两份原文和署名，用户接受后才下载；接受记录绑定「版本:MODEL_LICENSE 摘要」，原文变化须重新接受。**法务复核结论出来后、出包（T23）前再最终确定许可处理**（含第三方声明页写法、是否保留按需下载方式） | `license.version=1.1`、`license.sha256=7dba975a…`（仅指 MODEL_LICENSE）、`FunASR-MODEL_LICENSE.txt` 进 qrc；未接受 → `engineRequestFor` 返回空 → 不带 `stream` |
| 其余候选 | **淘汰** `zipformer-bi-2023`、`zipformer-small-ctc-zh`；`streaming-zipformer-ctc-zh-int8-2025-06-30` **仅存档**（纯中文后备方案 B，不登记模型条目、不核对许可、不补测） | `models.json` 只有一个流式条目 |
| 止损 | D6 本次不触发；若法务否定 paraformer，回到 G1 讨论（D6 止损，或 D7 改纯中文作用域并启用后备方案 B） | — |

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

1. 法务复核结论回填本文第 2 节「许可」一行，并据此定稿 `models.json` 的 `license` 字段与许可页文案。
2. 第三方声明（`THIRD_PARTY_LICENSES.md`、`packaging/installer/NOTICE.txt`）目前只列 SenseVoice-Small，**没有流式 Paraformer 的署名与许可链接**；
   按法务结论补「不随包、按需下载、接受许可」一行（T22 未改：涉及打包与许可最终处理）。
3. 核对出包产物不含任何流式模型文件；`asr/streamModelId` 为空时行为与基线一致（v3 T23 验收）。
