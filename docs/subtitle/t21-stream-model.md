# T21：Paraformer 流式草稿（实验开关）

> **2026-12-24 用户决定：删除 Paraformer 草稿模型**（原话「删掉旧的草稿模型」）。设置开关、下载条目、许可文本和
> `asr/streamModelId` 已移除；草稿改由定稿模型滚动识别当前句（`asr/draft=rolling`，引擎 `stream_kind="rolling"`）。
> 依据：评测集连续中文语音，草稿错字率 Paraformer 38.5%（断句阈值 500 ms 使草稿每 1.4 s 重开一句；改为 1200 ms 后 10.7%），
> 滚动识别 6.6%，终稿 6.5% → 6.1%。以下内容只作历史记录。

G1 选项 2 只选用 `streaming-paraformer-bilingual-zh-en-int8`。`models.json` 的 `models` 仍是两个定稿模型；独立的 `streamModels` 数组只有一个 `role: "stream"` 条目，不能用它替换 `asr/modelId`。不随包分发模型或 `test_wavs`，不预取、不随开关下载。中英混说时实时字幕准确度较低，最终字幕以句末定稿为准。

`streaming-zipformer-ctc-zh-int8-2025-06-30`：存档，作为纯中文后备，未登记条目、未核对许可。其余两项已淘汰。

## 来源与许可

流式识别模型：Paraformer（speech_paraformer_asr_nat-zh-cn-16k-common-vocab8404-online），版权所有 © 阿里巴巴集团（达摩院 / 通义实验室 FunASR 团队），依据 FunASR Model Open Source License v1.1 及 Apache License 2.0 提供；ONNX 转换：k2-fsa / csukuangfj（sherpa-onnx-streaming-paraformer-bilingual-zh-en）

- 三份模型文件的文件名、字节数、SHA256 和下载 URL 以 `/workspace/subrec-s1-results-20261212/supplement.md` §1.1 为准。PC3 于 2026-12-14 现场用 `Get-FileHash` 复核，结果与 `pc3_hashes.txt` 一致，共 237,202,501 字节。
- `supplement.md` §1.1 记录的实际单文件下载地址为 `https://huggingface.co/csukuangfj/sherpa-onnx-streaming-paraformer-bilingual-zh-en/resolve/main/<file>`，镜像 `https://hf-mirror.com/` 使用相同路径。清单沿用 SenseVoice 惯例，将两源的 `main` 固定为 T13 §8.2、§10 所列 commit `8e40c43232a1c5c66c82111efc5820d3accca11b`。两个 ONNX 的 SHA256 与该 commit 的 HF LFS 一致；`tokens.txt` 非 LFS，以 PC3 实测为准。
- T13 §8.0、§8.5、§8.6：许可页通过 Qt 资源提供两份原文。Apache-2.0 全文复用仓库的 `packaging/licenses/asr/sherpa-onnx.LICENSE`；FunASR v1.1 原文的 SHA256 为 `7dba975a2069691db4992b0592d70828b330d2f8a30a71450f4e152a554e84f8`。更新许可须复核原文和署名，不能沿用旧摘要的接受记录。

## 设置页接入

1. 新 UI「设置 → AI 字幕 → 流式字幕草稿（实验性）」通过 `ModelCatalog.streamModelId` 读写 `asr/streamModelId`，缺省 `""`（关）。开启时写 `ModelCatalog.streamModel.modelId`，关闭时写空串，切换不会发起下载。仅影响下一次录制，录制及收尾锁定期间不可改。流式模型行独立于定稿模型单选框，可通过「许可与署名」查看原文。
2. `ModelCatalog.streamModel` 与 `modelInfo(id)` 提供 `displayName`、`attribution`、`licenseName`、`licenseText`（保留名称要求、署名、两份原文）、`licenseUrl`、`apacheLicenseUrl`、`licenseSha256`、`licenseAccepted`、进度及 `errorText`。监听 `catalogChanged`；底层是 `ModelManager` 的 `streamModels` 动态属性和既有 `modelsChanged` 信号。
3. `downloadState` 为 `notInstalled`、`downloading`（含校验）、`ready`、`failed`（含 stale 或安装后许可失效）。`status` 保留原始细分状态。流式下载不占用定稿模型列表或改变定稿可用性。
4. 显式调用 `requestDownload(id)` 触发 `licenseRequired`，复用现有 D3 对话框。仅在展示本次条款并确认后调用 `acceptLicenseAndDownload(id)`。UI 沿用 `asr/licenseAccepted/<id>` 和 `asr/licenseVersion/<id>`；下载器和加载入口以模型根目录 `license-accepted.json` 中该 ID 的 `版本:MODEL_LICENSE摘要` 为准。取消、删除沿用 `cancelDownload`、`remove`。

## 加载与回退

- 下载器逐文件校验长度和 SHA256，校验失败删除临时文件后换源，全部失败不写安装标记。重试时不能只按大小跳过已有流式文件。加载前检查文件、大小、安装记录中的清单版本、文件名、摘要和修改时间，不在录制启动时重算整套模型的 SHA256。
- `SubtitleService` 在中文实时 Job 开始时分别向 provider 查询定稿 ID 和非空流式 ID。`ModelManager::engineRequestFor(streamId)` 仅填返回值的 `stream` 部分；服务将其合入定稿请求。`asr/streamEndpointSilenceMs` 默认取 `LiveConfig::endpointSilenceMs`，下限 500 ms；另外两条规则为 2400 ms 和 `LiveConfig::maxSegmentMs`。1 线程，T15 宿主使用 `greedy_search`，Paraformer 末次解码前设 `is_final=1`。
- 开关为空不查询流式条目、不产生回退原因。已选但未下载、未接受许可、校验失败或 stale 时，服务在现有 `ServiceDiagnostics.streamFallbackReason` 记 `missing`，不发送 `load.request.stream`，不伪造宿主回复。原有预填请求的二次校验失败仍记 `stale`。宿主能力和 Job 级 `streamDisabled` 仍由 runner 在每次 `load` 前检查；宿主加载时才发现缺文件则沿用 `loaded.streamFallbackReason=missing`。均不新增协议字段。

## 测试环境依赖（T22 补记）

- NEW_UI=ON 构建的 `subtitle_live_ui_tests`（含本包的 `streamSettingsSwitchOptIn`、`streamSettingsDownloadStates`、`streamSettingsLicenseGate`）以及 `subtitle_view_tests`、`theme_controller_tests`、`ui_controls_tests` 断言 QML 警告数为 0、图标可栅格化，**需要 Qt SVG 图像插件**（`imageformats/libqsvg.so`；Debian/Ubuntu 系统 Qt 为 `qt6-svg-plugins`，自带 Qt 安装需含 Qt SVG 模块）。缺插件时 QML 打出 `Error decoding … .svg: Unsupported image format`，上述用例与汇总用例 `subrec_ui` 失败，属环境原因，不是代码回归（T21 全量报告：装回插件后 ui-tests 43/43、NEW_UI=ON 全量只剩 `record_seconds_subtitle_live`）。
- 选型、分发、许可与 T24 观测项见 `g1-stream-model-decision.md`；回退原因取值见 `interface-contract.md` §9（F4 许可未接受与 F5 stale 都记 `missing`）。
