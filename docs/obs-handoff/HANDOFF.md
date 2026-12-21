# SubRec OBS 对齐版 · 交接总览（HANDOFF）

> 面向接手的新 bot。整理时间：2026-12-21（America/Tijuana，UTC-8）。
> 本目录 `docs/obs-handoff/` 只放文档与纯文本汇总，不改动任何代码、构建或 CI 文件。
> 文中 PC3 的 Windows 用户名与主机名已脱敏为 `<PC3_USER>` / `LAPTOP-<REDACTED>`。

---

## 1. 项目背景与 OBS 对齐架构

- SubRec 是 Windows 屏幕录制 + 实时字幕工具。本轮目标是把实时字幕（ASR）管线**对齐 OBS Studio / `obs-localvocal` 的设计**：进程内识别引擎、VAD 分段、带时间戳的 final 输出，替代旧的子进程识别宿主方案。
- 主程序 `appSubRec`：Qt 6.8.0 + MinGW 13.1（GCC）；识别引擎侧：MSVC x64 静态 CRT `/MT` + sherpa-onnx（SenseVoice-small），通过 C ABI 封装 DLL 供 MinGW 主程序动态加载（见 D1）。
- 为保留 SubRec 独有能力，预留了 **4 个 SubRec 独有接口**，是否激活按 PC3 shortfall 实测阈值决定：
  1. `IAsrBackend` / `ChildProcessBackend`：识别后端抽象；子进程后端可在进程内 DLL 不可用时兜底。
  2. `IAudioArchiveSink` / `WavArchiveSink`：录制音频归档（WAV），供离线复核。
  3. `IOfflineSubtitleFinalizer`：录制结束后用归档音频做离线精修字幕。
  4. `ITimelineMapper`：字幕时间轴与录制/暂停时间轴的映射。
- 评估工具 `obs_gap_eval.py` 会输出 M1–M10 指标，并在 “Activation” 小节给出各预留接口是否激活的结论。

## 2. 5 项已批准核心决策（D1–D5）

| 决策 | 取值 | 内容 |
|---|---|---|
| D1 | **A** | MSVC `/MT` C ABI 封装 DLL `subrec_asr_engine.dll` + MinGW 主程序用 `LoadLibraryExW(..., LOAD_WITH_ALTERED_SEARCH_PATH)` 动态加载。 |
| D2 | **A** | P1–P4 新旧管线共存（`asr/pipeline=obs\|legacy`，默认 `obs`）；冻结头只增不破；P5 删除 legacy 延后到 PC3 shortfall 实测后拍板。 |
| D3 | **A** | `autotest` 包的 `asr/` 同时打入 `subrec_asr_engine.dll` 与 `subrec-asr.exe`；正式发布包（`portable.zip`、`setup.exe`）不含 `asr/`。 |
| D4 | **A** | 保留冻结 UI/QML 属性名，零 UI 回归。 |
| D5 | **B** | 可选流式 Paraformer 草稿默认关闭；drop-oldest 初始阈值 `maxLagMs=8000` / `keepMs=2000`。 |

## 3. 分支、关键 Commit 与 CI 历史

### 3.1 分支
| 分支 | 提交 | 说明 |
|---|---|---|
| `main` | `42e2bc9` | 主干，保持原样。 |
| `ai-subtitle-stream-t23` | `7e33d58a` | 上一阶段流式字幕分支，保持原样。 |
| `ai-subtitle-obs` | `88454111` | OBS 对齐开发分支（本目录所在分支）。 |

### 3.2 `ai-subtitle-obs` 关键里程碑
| 提交 | 内容 | CI |
|---|---|---|
| `c941c8ac` | P0–P4：OBS 对齐管线实现、新旧共存 | CI Run `#50598064734` 全绿 |
| `c33457db` | P6：shortfall 测试矩阵与评估工具 | CI Run `#50641482272` 全绿（MinGW 570/570 + MSVC 137/137） |
| `9d01ba20` | 仅改 `tools/*.ps1`：修复 PC3 脚本两个 bug（工作组账户解析 `0x80070534`；注册表恢复缺项） | 未跑（纯脚本） |
| `b058087e` | 仅改 `tools/*.ps1`：OBS 矩阵 AutoTest 默认使用新 UI（`-UiMode new\|old`，默认 new） | 未跑（纯脚本） |
| `84c38889` | `fix(obs,ui)`：非流式 VAD 段在接近 `vad_max_segment_ms` 时强制切分以便直播中出 final；统一 `currentLine` 发布/清理；任务栏浮层不再对无原生句柄/正在关闭的窗口调用 `winId()`；`app.exec()` 返回后、引擎销毁 `mainWindow` 前解绑 `taskbarOverlay` 与 `hotkeyController` | 未跑 |
| `88454111` | `fix(obs,ui)`：按审查意见返工 `84c38889`——纠正根因（PC3 `currentLine=false` 源于 17.7s 起播 + 10s 连续语流强切后解码完成晚于 30s 停录，不是 180 样本 shortfall），回退 512 样本 slack，保留 `cut > keep` 前进保护并拒绝 1..32ms 的非法 `vad_max_segment_ms`；保留 legacy 管线 `currentLine` 语义；新增 `[SubDiag:obs]` 诊断；完善新 UI 退出拆解（`HotkeyController::detach()`）；新增 `taskbar_overlay_tests` 真实 QWindow 回归并纳入 Windows CI | **尚未跑**，待用户同意后触发 |

### 3.3 看板
- 进度看板：https://cursor.com/canvas/store-e87e5ccc-39b3-4c4d-8485-ec0f06a134f2/4a36a23c-218a-4e1a-9f8e-36888f897acf
- 类图：https://cursor.com/canvas/store-e87e5ccc-39b3-4c4d-8485-ec0f06a134f2/4fc94be9-ee59-40ae-8b14-0e6b088a1fe3

## 4. PC3 真机测试现状与硬红线

### 4.1 部署
- PC3（Windows 10）部署目录：`D:\SubRec_test\obs_c33457d\`，内含程序 `app\` 与脚本 `run_obs_shortfall_matrix.ps1`（当前为 `b058087e` 版本；旧版有带时间戳的 `.bak.*` 备份）。
- `appSubRec.exe` 只能由脚本注册的**交互式一次性计划任务**拉起。

### 4.2 实测结论
| 测试 | 结论 |
|---|---|
| `smoke1c`（`c33457db` 包 + `9d01ba20` 脚本，T1 · G0/G1/G2 各 1 轮 60s） | 验证了脚本两个修复：原生 `USERDOMAIN=WORKGROUP` 下三轮计划任务均启动成功；脚本自身恢复注册表后 `DIFF_COUNT=0`。G0 通过（exit 0）；G1 走进程内 DLL、G2 走 `subrec-asr.exe` 子进程，均录满 60s 成片有效，但录制期间 PC3 无声音播放（全静音约 -91 dB），字幕 0 条、exit 4。`obs_gap_eval.py` 总评 `insufficient_data`。详见 `pc3-tests/smoke1c-*.md`。 |
| `obs_newui_smoke`（`b058087e` 脚本，新 UI，T1/G1 30s） | **首次在真机新 UI 下录得真实音频和 6 条字幕**，日志确认加载新 UI（`glView` / `mainWindow`，无 `falling back to old UI`），manifest `uiMode: "new"`。但 AutoTest exit 4：`currentLine=false`。后续根因分析确认：实时字幕链路本身完好，`currentLine=false` 因 **17.7s 起播 + 10s 连续语流强切晚于 30s 停录**，首个 final 在停录后才产生。同时暴露新 UI 退出期 `qwindows.dll` `0xc0000005` 崩溃（`mainWindow` 平台窗口反复重建）。两个问题已在 `84c38889` + `88454111` 修复（待 CI 与真机复验）。注册表 `DIFF_COUNT_AFTER_SCRIPT=0`。测试后 PC3 锁屏且反向隧道断开。详见 `pc3-tests/newui-smoke-*.md`。 |

### 4.3 PC3 硬红线（严禁违反）
- **严禁通过 SSH 直接启动 `appSubRec.exe`**（会 `0xC0000005`），必须经由脚本的交互式一次性计划任务。
- 严禁截屏。
- 严禁碰 `SubRec-NewUI-f24864d`。
- 严禁覆盖验收成片。
- 严禁恢复 L-R 设置备份。
- 严禁进 S2。
- 改设置前先备份，测完恢复并核对 `DIFF_COUNT=0`。
- 花钱、下载模型、推代码、开 PR 必须先经用户批准。

## 5. 新 bot 接手后的下一步（按顺序）

1. **确认 `88454111` 审查通过**：`SubRec-obs-newui-fix-rereview.md` **正在复审中**（整理本目录时仅有“审查进行中”的开头部分，故未收入 `reviews/`）。报告落盘后可再补同步到 `reviews/`。
2. **征得用户同意后触发 Windows CI**（`fast=false`），验证 MinGW + MSVC + 新增的 `taskbar_overlay_tests`。
3. **待 PC3 唤醒且反向隧道恢复后**，用 CI 新包部署 PC3（部署前备份旧文件），播放**受控真实语音音频**（0–2s 起播、句间停顿 ≥500ms）复跑新 UI T1/G1 冒烟（≥3 次），确认 `currentLine=true` 且零 `qwindows.dll` 退出崩溃。
4. **跑完整 OBS shortfall 矩阵**（T1–T7 / G0–G2），用 `obs_gap_eval.py` 出最终评估，再决定是否启动 P5 删除 legacy 管线，以及 4 个预留接口是否激活。

## 6. 目录索引

| 文件 | 用途 |
|---|---|
| `HANDOFF.md` | 本交接总览。 |
| `design/SubRec-obs-aligned-design.md` | OBS 对齐总体设计（架构、接口、阶段计划、决策依据）。 |
| `reviews/SubRec-obs-p6-rereview4.md` | P6（`c33457db`）第四轮复审报告。 |
| `reviews/SubRec-obs-p6-pc3fix-review.md` | PC3 脚本修复（`9d01ba20`）审查报告。 |
| `reviews/SubRec-obs-newui-fix-review.md` | 新 UI 冒烟修复（`84c38889`）首轮审查报告（Fail，P1×1、P2×3、P3×6，已由 `88454111` 返工）。 |
| `reviews/SubRec-obs-newui-fix-rereview.md` | （暂未收录）`84c38889` + `88454111` 复审，正在复审中。 |
| `pc3-tests/smoke1c-summary.md` | PC3 `smoke1c` 实测汇总。 |
| `pc3-tests/smoke1c-obs_gap_eval.md` | `smoke1c` 的 `obs_gap_eval.py` 评估报告。 |
| `pc3-tests/smoke1c-obs_gap_eval.json` | `smoke1c` 评估的 JSON 原始结果。 |
| `pc3-tests/newui-smoke-summary.md` | PC3 新 UI G1 冒烟实测汇总。 |
| `pc3-tests/newui-smoke-obs_gap_eval.md` | 新 UI 冒烟的 `obs_gap_eval.py` 评估报告。 |
