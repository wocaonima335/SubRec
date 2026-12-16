# T23 出包检查清单（流式模式，内部测试包）

状态：T23 前本地准备（Claude 终端，2026-12-16）。执行：Linuxdo（CI 与产物核对），Claude 审结果。
范围：v3 T23「CI 全量构建与 Windows 包；`asr/streamModelId` 默认空时行为与基线一致；流式模型不随包分发」。
**本轮只出内部测试包**：不打 tag、不发 release。U6 已批准（2026-12-16）：法务复核已批准，许可已在 T23 前定稿，`THIRD_PARTY_LICENSES.md` §8 已补 Paraformer 条目（G1 决议 §2、§4）。
打包材料 `packaging/installer/NOTICE.txt`、`packaging/licenses/asr/NOTICE.txt` 补流式模型说明一行，要另行批准，在正式发布前完成。

## 1. CI 触发（D2 / U7：推送已有条件批准，按规划「推送方案」经管家核对后另行派单）

- `windows-build.yml` 的 `push` 只对 `main`、`ai-subtitle-m0`、`v*` tag 触发。流式分支推到 GitHub 新分支后，**必须手动** `workflow_dispatch --ref <分支>`。
- 参数：`fast=false`。`fast=true` 会跳过 asr-msvc 和 autotest 两个作业，T24 要用的 `*-win64-autotest` 产物就不会生成。`test_filter` 留空，跑全量 ci 用例。
- 不合入 main、不开 PR、不打 tag，`.github` 与打包配置都不改。CI 失败时在同一分支追加修复提交（只改 `.cpp`/测试）后重跑。

## 2. 三个作业的通过标准

| 作业 | 内容 | 通过标准 | 首次重点 |
|---|---|---|---|
| `build`（MinGW） | 官方 app（`build/ci-new-ui`）、`build/ci-tests` 的 `-L ci` 用例、AI 字幕库与 `subrec-asr` | ci 用例全绿；`subtitle_m0_link_check` 与 `subrec-asr --version` 检查通过 | T14–T22 的流式代码与新用例**第一次在 Windows 上编译和运行**（`asr_host_tests` 的 `host_stream_*`/`stream_*`、`subtitle_d_service_stream_*`、`subtitle_w_stream_*`、`autotest_stream_*`、`stream_*` 模型用例） |
| `asr-msvc`（MSVC） | `tools/asr_host` + `asr_host_tests`（`-DSUBREC_ASR_WITH_SHERPA=ON`），`ctest -LE needs_asr_model` | 全绿；产物 `subrec-asr-win64` | 流式引擎 / 宿主线程**第一次用 MSVC 编译**，包括 `engine_sherpa_stream.cpp` 对 sherpa C API `OnlineRecognizer` 的调用 |
| `autotest` | 把 `subrec-asr-win64` 合进 hooks-on 的 autotest 应用 | 产物 `*-win64-autotest` 含 `asr/subrec-asr.exe`、sherpa/onnxruntime DLL 及其许可 | T24 用的就是这个包 |

Windows 上已知会因环境失败的用例，CI 本身已经通过 `-LE` 排除：`device`、`needs_ffmpeg_test_components`、`needs_powershell`、`needs_asr_model`。
除此之外的失败都按新增失败处理，查清原因后才能出包。并行负载下容易失败的既有用例（`single_instance`、`subtitle_pipeline_hung_host_throughput`、
`fakehost_hb_stream_and_off`，见 T22 报告 §11.4）如果失败，单独重跑一次，并记录结果。

## 3. 产物核对（每个产物逐项打勾）

| # | 检查 | 方法 | 预期 |
|---|---|---|---|
| P1 | 流式模型不在任何产物里 | 对 portable zip、installer 解包目录、`*-win64-autotest` 列出所有文件，查 `encoder.int8.onnx`、`decoder.int8.onnx`、`tokens.txt`、`streaming-paraformer*`、`*.onnx` | 只允许 `asr/silero_vad.onnx`（autotest 包、VAD 已批准时）。**注意**：`package.py::validate_asr` 只用白名单拦 `asr/` 目录；`asr/` 以外的 `models/` 目录不会被拒（T23 本地探针），所以这一项必须人工核对 |
| P2 | 官方 portable/installer 不含 `asr/` | 列目录 | 与 workflow 头注释一致：官方包不带 `asr/` 和模型 |
| P3 | 流式条目只是元数据 | `subtitle/models/models.json` 经 qrc 编进程序；`streamModels` 只有 1 条 `streaming-paraformer-bilingual-zh-en-int8`，3 个 URL 都锁在 HF commit `8e40c432…` | 与 `g1-stream-model-decision.md` 一致 |
| P4 | `asr/streamModelId` 缺省为空 | 干净的用户配置首次启动后看设置页：「流式字幕草稿（实验性）」开关为关；注册表 / ini 里没有 `asr/streamModelId`，或值为空 | 关 |
| P5 | 默认关时与基线一致 | 本地与 CI 用例：`subtitle_d_service_stream_model_settings`（default-off，load 不带 stream）、`host_stream_load_without_stream_baseline`、`stream_load_without_stream_baseline`（宿主逐条一致，hello 只多 `features`）、`subtitle_w_stream_lag_absent_matches_legacy`、`check_off_equivalence.py` 18/18、伪流式回归 187/187（`pseudo-stream-freeze.md` §5、§7） | 全绿 |
| P6 | 打开开关不会自动下载 | autotest 包手动操作：打开开关后状态为「未下载」，网络上没有请求；点「下载」才弹许可对话框 | 与 T21 一致 |
| P7 | 第三方声明 | 产物里的 `THIRD_PARTY_LICENSES.md` §8 要有「Paraformer 流式草稿模型」表格行和「Streaming draft model」记录（许可已定稿，法务已批准）；打包 NOTICE 两份的补充待另批 | 条目存在 |
| P8 | 版本与哈希 | 记录 CI 运行链接、分支、HEAD、各产物名与 SHA256 | 写进 T23 回报 |

## 4. 交给 T24 的输入

- `*-win64-autotest` 产物（P1–P8 已核对）及其 SHA256。
- 流式模型在 PC3 上的获取方式（需用户批准，见规划 §4 的 B1）：应用内接受许可后按需下载（URL 锁 commit），或复用 S1 时下载过、SHA256 一致的三个文件。
- 分析脚本 `tools/subtitle_eval/t24_stream_observe.py`（C-3）与 F8 观测约定 `t24-f8-observation.md`。
- G1 必报观测项（`g1-stream-model-decision.md` §3），以及 U3 的「暂停瞬间显示」专项观察。
