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

> **2026-12-29 模块拆分**：文字处理链、引擎内部、管线接口已拆开，旧管线的代码集中到 `subtitle/legacy/` 和
> `tools/asr_host/legacy/`（开关 `SUBREC_BUILD_LEGACY_SUBTITLE`，默认 ON）。本目录文档里的旧文件路径见
> `docs/subtitle/interface-contract.md` §18.4 的对照表。

## 2. 5 项已批准核心决策（D1–D5）

| 决策 | 取值 | 内容 |
|---|---|---|
| D1 | **A** | MSVC `/MT` C ABI 封装 DLL `subrec_asr_engine.dll` + MinGW 主程序用 `LoadLibraryExW(..., LOAD_WITH_ALTERED_SEARCH_PATH)` 动态加载。 |
| D2 | **A** | P1–P4 新旧管线共存（`asr/pipeline=obs\|legacy`，默认 `obs`）；冻结头只增不破；P5 删除 legacy 延后到 PC3 shortfall 实测后拍板。 |
| D3 | **A** | `autotest` 包的 `asr/` 同时打入 `subrec_asr_engine.dll` 与 `subrec-asr.exe`；正式发布包（`portable.zip`、`setup.exe`）不含 `asr/`。 |
| D4 | **A** | 保留冻结 UI/QML 属性名，零 UI 回归。 |
| D5 | **B** | 草稿由定稿模型滚动识别（2026-12-24 用户决定删除原可选的 Paraformer 草稿模型）；2026-12-26 起：句子满 5 s 放宽、满 7 s 尽快在标点处断开，数字里的小数点不断句；Silero 听不到人声但声音不静音时，用识别模型听最近 5 s，认出歌词就按停顿逐行出，一行不足 6 个字时短停顿和逗号都不断行（2026-12-27）；“常用词纠正”（`asr/glossary`）和词库（`asr/wordPacks`，`subtitle/service/word_packs.h`）同时作用于草稿和定稿，词库可在录制中切换；线程数默认 2（逻辑核少于 8 个时为 1）；drop-oldest 初始阈值 `maxLagMs=8000` / `keepMs=2000`。 |

## 3. 分支、关键 Commit 与 CI 历史

### 3.1 分支
| 分支 | 提交 | 说明 |
|---|---|---|
| `main` | `42e2bc9` | 主干，保持原样。 |
| `ai-subtitle-stream-t23` | `7e33d58a` | 上一阶段流式字幕分支，保持原样。 |
| `ai-subtitle-obs` | `88454111` | OBS 对齐开发分支。其后新增交接文档提交与单测修复 `42fee191`（本地 `8faa4933` 的 cherry-pick），分支最新 HEAD 见提交历史。 |

### 3.2 `ai-subtitle-obs` 关键里程碑
| 提交 | 内容 | CI |
|---|---|---|
| `c941c8ac` | P0–P4：OBS 对齐管线实现、新旧共存 | CI Run `#50598064734` 全绿 |
| `c33457db` | P6：shortfall 测试矩阵与评估工具 | CI Run `#50641482272` 全绿（MinGW 570/570 + MSVC 137/137） |
| `9d01ba20` | 仅改 `tools/*.ps1`：修复 PC3 脚本两个 bug（工作组账户解析 `0x80070534`；注册表恢复缺项） | 未跑（纯脚本） |
| `b058087e` | 仅改 `tools/*.ps1`：OBS 矩阵 AutoTest 默认使用新 UI（`-UiMode new\|old`，默认 new） | 未跑（纯脚本） |
| `84c38889` | `fix(obs,ui)`：非流式 VAD 段在接近 `vad_max_segment_ms` 时强制切分以便直播中出 final；统一 `currentLine` 发布/清理；任务栏浮层不再对无原生句柄/正在关闭的窗口调用 `winId()`；`app.exec()` 返回后、引擎销毁 `mainWindow` 前解绑 `taskbarOverlay` 与 `hotkeyController` | 未跑 |
| `88454111` | `fix(obs,ui)`：按审查意见返工 `84c38889`——纠正根因（PC3 `currentLine=false` 源于 17.7s 起播 + 10s 连续语流强切后解码完成晚于 30s 停录，不是 180 样本 shortfall），回退 512 样本 slack，保留 `cut > keep` 前进保护并拒绝 1..32ms 的非法 `vad_max_segment_ms`；保留 legacy 管线 `currentLine` 语义；新增 `[SubDiag:obs]` 诊断；完善新 UI 退出拆解（`HotkeyController::detach()`）；新增 `taskbar_overlay_tests` 真实 QWindow 回归并纳入 Windows CI | **尚未跑**。复审结论 **Fail**（见下），且新增 CI 步骤因 `N-P1-1` 预计必红；已由 `42fee191` 修复单测（见下） |
| `42fee191`（本地 `8faa4933`） | `test(ui)`：仅改 `tests/ui/taskbar_overlay_tests.cpp`（+43/-6），修复 `N-P1-1` 与 `R-P2-2`（见 3.3）；运行时代码、冻结头与 QML 未动。本地 `8faa4933` 基于 `88454111`，cherry-pick 到文档提交 `a218c1d0` 之上得到 `42fee191`，文件内容与 `8faa4933` 一致 | **尚未跑**；`#ifdef Q_OS_WIN` 分支待 Windows CI 实跑 |

### 3.3 `88454111` 复审状态（`reviews/SubRec-obs-newui-fix-rereview.md`，已落盘并收录）
- **结论：Fail — P1: 1，P2: 2，P3: 4**（审查区间 `b058087e..88454111`，即 `84c38889` + 返工 `88454111`）。
  - P1 ×1：**`N-P1-1`**（新增）`tests/ui/taskbar_overlay_tests.cpp:154-157` 断言“`SurfaceAboutToBeDestroyed` 时 `handle()` 为空”，与 Qt 销毁顺序相反，Windows 上必然失败；新增 CI 步骤 `.github/workflows/windows-build.yml:336-346` 会让 build job 变红并阻断打包/发布。
  - P2 ×2：**`R-P2-1`**（上轮 P1-1 残留）受控音源、录制时长下限和 PC3 ≥3 次复测都没落地；**`R-P2-2`**（上轮 P2-3 残留）新 Windows 回归不经过原生过滤器，换回基线代码同样全绿，退出期崩溃路径仍没有“先红后绿”的锁定。
  - P3 ×4：`N-P3-1` late-final 用例断言偏弱；`N-P3-2` `noFinalDuringLive` 区分不了信号断链；`N-P3-3` Live 可见性用例余量依赖首个 lineTimer tick；`N-P3-4` OFF 等价检查器被整体放宽且未披露。
- **修复进展（2026-12-21）**：Codex 修复提交本地 `8faa4933`（cherry-pick 到远端后为 `42fee191`）仅修改 `tests/ui/taskbar_overlay_tests.cpp`：
  - `N-P1-1`：移除 Windows 专属的“`SurfaceAboutToBeDestroyed` 时 `handle()` 为空”断言，改为在所有平台断言**回调期间 `handle()` 非空**，并保留 `destroy()` 返回后 `handle()` 为空、`SurfaceCreated` 不增加的断言。
  - `R-P2-2`：在 `#ifdef Q_OS_WIN` 分支中，窗口 attach 并 `destroy()` 后，通过 `QAbstractEventDispatcher::filterNativeEvent("windows_generic_MSG")` 依次投递 `WM_DPICHANGED` 与 `TaskbarButtonCreated`（`RegisterWindowMessageW`），每次断言 `handle()` 仍为空、`created` 不增加。提交说明称基线 `b058087e` 的过滤器会经 `hwndFor()` → `winId()` 重建已销毁窗口，因此该回归在基线下应变红。
  - 宿主机（Linux/offscreen）验证：Codex 自测记录为 `taskbar_overlay_tests` 构建通过、直接运行 `all checks passed`、Linux 源文件级 `-Wall -Wextra -Werror` 编译无告警、`git diff --check` 通过。管家通报的“43/43 新 UI 测试、508/508 CI 测试通过”在宿主机上**未找到对应日志**，此处不作为已核实结论。
  - **未验证项**：`#ifdef Q_OS_WIN` 分支在 Linux 宿主机上不编译，仍待 Windows CI 实跑；基线下该回归是否变红也未实际运行确认。`42fee191` 本身尚未经过独立复审。
- 仍待处理：`R-P2-1`（PC3 受控音源复测）与 P3 `N-P3-1`～`N-P3-4`。
- 上轮 10 项：**P2-1、P3-1～P3-6 已关闭**；P1-1、P2-2、P2-3 部分关闭（P2-2 只剩 P3 级残留）。512 容差已完整回退，根因已更正，D5=B 未动，冻结头/QML 0 改动，legacy 除 shutdown（P3-5 要求的有意变化）外逐路径等价，新诊断日志与 `obs_gap_eval.py` 完全兼容。

### 3.4 看板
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
| `obs_newui_smoke`（`b058087e` 脚本，新 UI，T1/G1 30s） | **首次在真机新 UI 下录得真实音频和 6 条字幕**，日志确认加载新 UI（`glView` / `mainWindow`，无 `falling back to old UI`），manifest `uiMode: "new"`。但 AutoTest exit 4：`currentLine=false`。后续根因分析确认：实时字幕链路本身完好，`currentLine=false` 因 **17.7s 起播 + 10s 连续语流强切晚于 30s 停录**，首个 final 在停录后才产生。同时暴露新 UI 退出期 `qwindows.dll` `0xc0000005` 崩溃（`mainWindow` 平台窗口反复重建）。两个问题已在 `84c38889` + `88454111` 修复，但 `88454111` 复审为 **Fail**（P1: 1，P2: 2，P3: 4，见 3.3），尚未经 CI 与真机复验。注册表 `DIFF_COUNT_AFTER_SCRIPT=0`。测试后 PC3 锁屏且反向隧道断开。详见 `pc3-tests/newui-smoke-*.md`。 |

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

> `N-P1-1` 和 `R-P2-2` 已由 `42fee191`（本地 `8faa4933`）修复单测，但 `#ifdef Q_OS_WIN` 分支尚未在 Windows 上实跑，需由下面第 1 步的 Windows CI 验证。

1. **征得用户同意后直接触发 Windows CI**（`fast=false`），验证 MinGW + MSVC + `taskbar_overlay_tests` 的 `#ifdef Q_OS_WIN` 分支实跑通过（包括 `SurfaceAboutToBeDestroyed` 期间句柄非空断言，以及 `destroy()` 后投递 `WM_DPICHANGED` / `TaskbarButtonCreated` 不重建窗口）。如有条件，可在基线代码上确认该回归为红。
2. **待 PC3 唤醒且反向隧道恢复后**，用 CI 新包部署 PC3（部署前备份旧文件），按 **`R-P2-1`** 要求复跑新 UI T1/G1 冒烟：
   - 使用**受控音源**：开始录制前播放已知测试音频（语音 **0–2s 起播、句间停顿 ≥500ms**），或启动前确认系统音频已在播放；
   - 录制时长满足 `SUBREC_AUTOTEST_RECORD_MS ≥ 首句开始 + asr/maxSegmentMs + 2000 + 250`；
   - 新 UI T1/G1 复测 **≥3 次**，确认 `currentLine=true`（日志含 `[SubDiag:obs] final … state=live shown=1`）以关闭 `R-P2-1`，并确认**零 `qwindows.dll` 退出崩溃**（≥3 次无 `CreateWindowEx failed` / WER 1000）。
3. **跑完整 OBS shortfall 矩阵**（T1–T7 / G0–G2），用 `obs_gap_eval.py` 出最终评估，再决定是否启动 P5 删除 legacy 管线，以及 4 个预留接口是否激活。

P3 `N-P3-1`～`N-P3-4` 仍未处理，可在上述步骤之间视需要安排（详见复审报告“残留与新增问题”）。

## 6. 目录索引

| 文件 | 用途 |
|---|---|
| `HANDOFF.md` | 本交接总览。 |
| `design/SubRec-obs-aligned-design.md` | OBS 对齐总体设计（架构、接口、阶段计划、决策依据）。 |
| `reviews/SubRec-obs-p6-rereview4.md` | P6（`c33457db`）第四轮复审报告。 |
| `reviews/SubRec-obs-p6-pc3fix-review.md` | PC3 脚本修复（`9d01ba20`）审查报告。 |
| `reviews/SubRec-obs-newui-fix-review.md` | 新 UI 冒烟修复（`84c38889`）首轮审查报告（Fail，P1×1、P2×3、P3×6，已由 `88454111` 返工）。 |
| `reviews/SubRec-obs-newui-fix-rereview.md` | `84c38889` + `88454111` 复审报告，结论 **Fail（P1: 1，P2: 2，P3: 4）**；列出 `N-P1-1`、`R-P2-1`、`R-P2-2` 及 P3 的修复要求。 |
| `pc3-tests/smoke1c-summary.md` | PC3 `smoke1c` 实测汇总。 |
| `pc3-tests/smoke1c-obs_gap_eval.md` | `smoke1c` 的 `obs_gap_eval.py` 评估报告。 |
| `pc3-tests/smoke1c-obs_gap_eval.json` | `smoke1c` 评估的 JSON 原始结果。 |
| `pc3-tests/newui-smoke-summary.md` | PC3 新 UI G1 冒烟实测汇总。 |
| `pc3-tests/newui-smoke-obs_gap_eval.md` | 新 UI 冒烟的 `obs_gap_eval.py` 评估报告。 |
