# PC3 新 UI 冒烟（newui_smoke）+ 推送 b058087e — 结果记录

时间均为 America/Tijuana（PST，UTC-8）。

## 结论
- 推送：成功。远端 `ai-subtitle-obs` 已从 `c33457db` 严格快进到 `b058087e496e6e56e8a4d7e15c953d476dd227cf`（10:21:38 PST），未强推、未开 PR、未触发 CI。
- PC3 部署：成功。旧脚本（9d01ba2）已备份，`b058087e` 脚本已部署且 SHA256 一致；PS 5.1 `-DryRun` 通过并打印 `UiMode: new`。
- 新 UI 冒烟：**确认拉起的是新 UI**（无 fallback 警告，预览控件 id 为新 UI 的 `glView`），manifest `uiMode: "new"`，录满 30 秒，有音频，`record.srt` 有 6 条字幕。
- **但有两个问题**：
  1. AutoTest 退出码 **4（FAIL）**：`subtitle check ok=1 cues=6`，但 `subtitle currentLine= false`，判定条件要求 `sawLine`，所以判 FAIL。
  2. 退出阶段 **appSubRec.exe 崩溃**：10:26:07 在 `platforms\qwindows.dll` 发生 `0xc0000005`（Application Error 1000 / WER APPCRASH），此前日志连续 10 次 `Failed to create platform window for QQuickWindowQmlImpl(... name="mainWindow")`。崩溃转储 `C:\Users\...\AppData\Local\CrashDumps\appSubRec.exe.20288.dmp`（PID 20288 即本次进程）。wrapper 记录的退出码仍为 4。
- 注册表：脚本自身恢复后 `DIFF_COUNT_AFTER_SCRIPT=0`，未用兜底备份；无残留 SubRec 进程或 ObsP6 计划任务。
- 收尾复查时 PC3 SSH 隧道中断：VPS 端转发报 `connect failed: Connection refused`，说明 PC3 到 VPS 的反向隧道已断开（PC3 可能睡眠或隧道掉线）。崩溃后的状态复查（10:28 左右）已看到 `LogonUI=1`（锁屏）。未能在 PC3 上跑 ffprobe；成片有效性是用拉回的同一文件（SHA256 一致）在云电脑上验证的，验证后已删除本地 mp4。

## 1. 推送
- 源仓库 HEAD `b058087e...`，分支 `ai-subtitle-obs`。
- `c33457db..b058087e` 只有 2 个提交：`9d01ba207ce7...`、`b058087e496e...`；只改了 `tools/run_obs_shortfall_matrix.ps1` 和 `tools/test_run_obs_shortfall_matrix.ps1`；`c33457db` 是祖先（严格快进）。
- 用临时裸仓 `/tmp/subrec-push-b058087e` 只读 fetch，dry-run 后普通 push，之后已删除临时目录。
- 推送后 `git ls-remote`：`ai-subtitle-obs` = `b058087e...`；`main` = `42e2bc9c...`、`ai-subtitle-stream-t23` = `7e33d58a...`，均未变。
- `gh pr list --head ai-subtitle-obs --state all`：无 PR。最近一次 CI 仍是 50641482272（07:05 PST），没有新触发。
- 源仓库：status 干净，push URL 仍为 `DISABLED_NO_PUSH`；`/workspace/subrec_publish` 仍在 `shell-batch1`。
- 本地 `tools/run_obs_shortfall_matrix.ps1`（b058087e）SHA256 = `f6981ee39193454c7cb0f76646502013ffc114cf5a60d28a514700f3b786ec51`。脚本参数：`-UiMode new|old`（默认 new）、`-Group`、`-Scenario`、`-Repeat`、`-DurationSec`（0–86400）、`-OutputRoot`、`-DryRun`。

## 2. PC3 跑前复查 / 备份 / 部署 / DryRun
- 开始时 `win3` 连接超时（隧道 10:22:58 断开），pc3fwd 管理进程 10:23:28 自动重连后恢复。
- 跑前（10:24:50）：LogonUI=0，subrec 进程 0，ObsP6 任务 0，`DIFF_COUNT_BEFORE=0`（导出 reg SHA256 与 `HKCU-SubRec-before-smoke1.reg` 相同：`8712660341da...`），`obs_newui_smoke` 不存在；USERDOMAIN=WORKGROUP（未覆写）；屏保 300 秒且安全。
- 旧脚本备份：`D:\SubRec_test\obs_c33457d\run_obs_shortfall_matrix.ps1.bak.20261220_102513`，SHA256 `dbb05d83be6e4d4f857a387c193ea9424f621c2b9c949aaa2ed7b86e23561a34`（9d01ba2）。
- 部署：`D:\SubRec_test\obs_c33457d\run_obs_shortfall_matrix.ps1`，SHA256 `f6981ee39193454c7cb0f76646502013ffc114cf5a60d28a514700f3b786ec51`，与云电脑一致。未重装 app\。
- DryRun（PS 5.1.19041，原生 WORKGROUP）：PARSE_ERRORS=0，DRYRUN_EXIT=0，输出 `UiMode: new`，计划为 T1/G1/run1/30s；账户候选 `LAPTOP-<REDACTED>\<PC3_USER>, <PC3_USER>`；DryRun 后输出目录未创建，`DIFF_COUNT_AFTER_DRYRUN=0`。

## 3. G1 新 UI 冒烟（30 秒）
- 命令：`run_obs_shortfall_matrix.ps1 -Scenario T1 -Group G1 -Repeat 1 -DurationSec 30 -UiMode new -OutputRoot D:\SubRec_test\obs_newui_smoke ...`，由交互式计划任务拉起，10:25:31–10:26:16，DRIVER_EXIT=0。
- manifest：`uiMode: "new"`（顶层和 metadata 都是），recordedMs 30000，configuredDurationSec 30，exitCode 4，taskResult 4，autotestVerdict FAIL，launchFailed/timedOut/killed 均为 false。
- wrapper：`$env:SUBREC_AUTOTEST_UI = 'new'`，`SUBREC_AUTOTEST_RECORD_MS = '30000'`。
- 新 UI 证据：
  - `falling back` 出现 0 次。
  - `PreviewItem set: FFGLItem(..., id="glView", name="previewView", ... geometry=0,0 734x412)`。`glView` 是新 UI `ui/qml/pages/record/PreviewSurface.qml` 里的 id；smoke1c（旧 UI）对应行是 `id="previewView" ... geometry=1,1 468x338`，即旧 UI `qml/Main.qml`。
  - 退出阶段出现 `QQuickWindowQmlImpl(... name="mainWindow")`。
- 成片：`record.mp4` 8,638,724 字节，SHA256 `1b3fb80bbc1a...89891`；h264 1920x1080 30.17s，aac 30.27s。
- 音频：有声音，mean_volume -25.1 dB，max_volume -4.1 dB。WASAPI samples=1441068，其中 generated_silence_samples=832908。
- SRT：`record.srt` 431 字节，6 条字幕（首条 00:00:19,592，末条结束 00:00:30,272）。
- ASR：G1 进程内引擎，`[SubDiag:obs] tick` 共 26 条。
- AutoTest 关键行：
  - `subtitle check ok=1 cues=6 lastEndMs=30272`
  - `subtitle currentLine= false cues= 6 dropped= 0`
  - `record_seconds_subtitle_live result= FAIL exit code 4`
  - 源码 `capture/autotest_subtitle.h`：`ok = state->sawLine && valid && video...`，所以 FAIL 是因为 `currentLine` 从未被观察到。smoke1c 旧 UI 同样是 `currentLine= false`，但那次 cues=0。
- 崩溃：`[App] aboutToQuit` 之后，从 10:26:07.103 起出现 `create: CreateWindowEx failed` 和 `Failed to create platform window for QQuickWindowQmlImpl(... "mainWindow")` 共 10 次；事件日志 10:26:07 Application Error：appSubRec.exe 在 qwindows.dll 6.8.0.0 崩溃，异常 `0xc0000005`，偏移 0x5bd28；10:26:14 写入 dmp。
- 注册表：`DIFF_COUNT_AFTER_SCRIPT=0`（after-script.reg SHA 与 before 相同）。
- 现场：subrec 进程 0，ObsP6 任务 0，LogonUI=0（10:26:30）；C 盘 Videos 最新文件仍是 12/2 的验收文件，未动。C 盘写入：AutoTest 临时设置目录 `...\Temp\appSubRec-PMNxSZ\ui.ini`（程序自身行为，smoke1c 也有）和崩溃转储。
- 之后：约 10:28 `LogonUI=1`；约 10:29 起 PC3 反向隧道断开，SSH 不可用。

## obs_gap_eval.py
exit 0，Overall **fail**（单轮 G1，没有 G0 对照）：M2 FAIL（maxPushNs 80700 > 50000），M6 FAIL（max rtf 2.05753，是收尾 done 那一拍；p95 0.028），M3/M4 PASS，其余数据不足。

## 落盘
- PC3：`D:\SubRec_test\obs_newui_smoke\T1\G1\run01\`；脚本备份 `D:\SubRec_test\obs_c33457d\run_obs_shortfall_matrix.ps1.bak.20261220_102513`。
- 云电脑：`/workspace/subrec-pc3-obs-newui-smoke/`（precheck/deploy/dryrun/run/post_ro/evt 输出、`pc3/obs_newui_smoke/` 日志、manifest、srt、subrec.json、wrapper，不含 mp4；`obs_gap_eval.md`）。
