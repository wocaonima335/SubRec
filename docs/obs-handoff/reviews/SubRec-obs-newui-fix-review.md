# SubRec OBS 新 UI 冒烟修复审查（84c3888 vs 基线 b058087）

- 审查对象：`84c3888973fd22f389e45ebd1e0f923860532c96`「fix(obs,ui): emit VAD max-segment finals while live and stop exit-time mainWindow recreation」，基线 `b058087e496e6e56e8a4d7e15c953d476dd227cf`，10 个文件 +249/-33。
- 审查方式：只读。材料为快照 `review_obs_newui_fix/`（fix.diff、files/、evidence/）、PC3 现场目录 `/workspace/subrec-pc3-obs-newui-smoke/`（含 `record.srt` / `record.subrec.json`）、仓库只读 `git show/grep`。离线探针只在 `/workspace/claude-run/work/.tmp_newui_fix_probe/` 下进行（`git archive` 导出副本，未改任何仓库）。
- 时间均为 PC3 本地时间（PST），日志行号指 `evidence/T1_G1_run01_SubRec.log`。

## 0. 总体结论：**Fail**

| 级别 | 数量 | 编号与一句话 |
|---|---|---|
| P1 阻断 | **1** | P1-1 问题 1 的根因判断与现场证据不符：10 s 强切在基线代码里已在 Live 期触发，真正的阻断是约 1.06 s 的解码耗时跨过了停止时刻；512 样本容差最多提前约 32 ms，对本次失败无效，按同样内容复测预计仍是 `currentLine= false` |
| P2 重要 | **3** | P2-1 新强切循环在 `vad_max_segment_ms` 为 1–32 时死循环、内存无界增长（探针已复现）；P2-2 问题 1 的新增单测没有复现真实失败路径（解码在 Live 期开始、在停止后才完成），3 条服务/会话用例在基线上基本也能通过；P2-3 问题 2 的 Windows 回归分支在 CI 中根本不编译、不运行，也没有模拟 DestroyWindow 期间的原生消息路径 |
| P3 建议 | **6** | P3-1 全部 `closingDown()` 守卫在崩溃窗口内恒为 false（Qt 6.8.2 探针实测），属于无效代码；P3-2 main.cpp 解绑的宏条件与挂接不对称；P3-3 用 `hotkeyController.attach(nullptr, nullptr)` 做解绑有副作用；P3-4 legacy 管线的当前行语义被顺带改动，没有对应 legacy 回归；P3-5 `shutdown()` 路径没有清当前行；P3-6 OBS 管线没有逐条定稿诊断日志，这是本次误判的直接原因 |

结论说明：
1. **问题 1（currentLine）没有修好。** 逐行核对日志、sidecar 和代码后：前 5 条字幕并不是 5 次解码，而是**同一个** 10 s 强切段（`segments[0]`，begin16k=311552，end16k=471552，长度正好 160000）经 CueBuilder 拆出来的 5 个 cue。这段解码在 **10:26:05.79 左右（Live 期）就已开始**，约 1.06 s 后（约 10:26:06.85）才完成；此时 AutoTest 已于 10:26:06.202 停止采样，服务也在 10:26:06.327 把 `recording` 置为 false，结果在会话层（只有 Live 状态才显示）、服务层（录制结束后丢弃）、AutoTest 层（只在 Recording 阶段采样）三处被挡掉。提交信息里的“差 180 样本”“只在 flush 时交付”都是把 `fed16k` 的发布时机读错了（详见第 1 章）。修复只把强切提前到“差一个 VAD 帧以内”，对约 1 s 的解码延迟没有作用。
2. **问题 2（退出期 qwindows.dll 崩溃）的修复方向正确、大概率有效**，但起作用的只是 `hwndFor()` 里的 `handle()` 守卫、`QPointer` 和 main.cpp 在引擎析构前的解绑；所有 `QCoreApplication::closingDown()` 守卫在 app.exec 返回到引擎析构这段时间里恒为 false（AutoTest 走 `_Exit`，更是始终为 false）。Windows 回归用例在 CI 中不运行，也没有 dump 调用栈佐证，必须在 PC3 复测才能关闭。
3. **冻结边界守住了**：冻结头文件（subtitle/*.h、subtitle/**/*.h、tools/asr_host/src/*.h、*audio_tap.h、*engine_fake.h）和 QML 都是 0 改动（`git diff --name-only b058087 84c3888 -- <冻结模式> '*.qml'` 为 0）；`subtitle_service.h` 没动，D4=A 冻结属性保持不变。legacy 管线的编译和接口完好，但 `subtitle_service.cpp` 顺带改了 legacy 的当前行清空时机（P3-4）。

## 1. 独立核实专章：30 秒内实际切出的前 5 条字幕为何在 Live 期没有触发 currentLine

### 1.1 前 5 条字幕其实是一段定稿
- `record.srt` 有 6 条 cue：19.592–20.392「军队经商，」、20.492–22.832、23.132–25.592、25.832–27.932、28.052–29.472「否则军法从事。」、29.472–30.272「段子是段子。」。
- `record.subrec.json` 里只有 **2 个 segment**：
  - `id 0`：begin16k=**311552**（19.472 s），end16k=**471552**（29.472 s），长度 **160000 = 10 s = maxSegmentMs**，文本覆盖前 5 条 cue；
  - `id 1`：begin16k=471552，end16k=484352（30.272 s，即录音末尾），文本为「段子是段子。」。
- 所以“前 5 条”只对应一次解码。`id 0` 正好 160000 样本长，说明它是 CAPI 在 `advance()` 里做的 maxSegment 强切（`tools/asr_host/capi/subrec_asr_capi.cpp:448-455`，基线为 `while (m_end - keep >= m_maxSegment)`，切点 `keep + m_maxSegment`），不是 Silero 的自然收尾。sherpa 的 `max_speech_duration`（`tools/asr_host/src/engine_sherpa.cpp:217-218`）超时后只会抬高阈值，不会恰好切在 160000。
- 为什么 VAD 一直没有自然收尾：cue 之间的间隔分别是 100/300/240/120 ms，都小于 `minSilenceMs=500`，属于连续说话。

### 1.2 19.47 s 之前为什么没有任何段
- `[WASAPI] finished ... generated_silence_samples= 832908`（日志 48291 行）：WASAPI 环回补了 832908/48000 ≈ **17.35 s** 静音，也就是前 17 秒多系统没有任何播放。
- 真实音频开始的标志：`[AudioMix] resync source= system reason= timestamp_jump error_us= 101841`（29959 行，10:25:53.729）；`mixer_diagnostic` 的 receiptDelayUs 从 3000 号的 121163 µs（28248 行，10:25:52.681）跳到 3300 号的 9506 µs、samples=480（31939 行，10:25:55.090）。10:25:53.73 减去 Running 时刻 10:25:36.055（84 行）≈ **17.7 s**。
- `post_ro.txt:703`：`Netease\CloudMusic\localdata` 在 10:25:52 被写入，和音频开始时间吻合。可见这次冒烟的音源不受测试脚本控制，是录制进行中途才开始播放的。
- `[SubDiag:stream] streamN=0`（48482 行）：流式草稿关闭（D5=B 默认关），Live 期唯一能显示的就是 VAD 定稿。

### 1.3 时间线证据链（关键：`fed16k` 只在 accept 返回后才更新）
代码前提：
- `subtitle/runtime/live_asr_worker.cpp:332` 调 `backend->accept()`，**返回后**才在 :335 执行 `m_stats.fed16k += count`；快照只在下一轮 `prepareFeed()` 的 `publish()`（:318）里更新。worker 线程在 accept 内阻塞期间，`drain()`（:389）也不会再从 tap 取数据，于是 `received16k` 冻结、tap 积压持续增长。`stats()`（:489-496）把 tap 积压折算进 `lagSec`。
- CAPI 的 decode 在 accept 内部同步执行（`subrec_asr_capi.cpp:291 → advance → :452 decode → :411 recognize`）。

| 时刻 | 日志行 | received16k | fed16k | tap 积压(48k) | lagSec | 解读 |
|---|---|---|---|---|---|---|
| 10:26:05.476 | 47067 | 467276 | 467276 | 0 | 0 | worker 跟得上，没有积压 |
| ≈10:26:05.79–05.80 | 48137 中 `lastProgressUtcMs=…65804` | — | 首次观察到 471372 | — | — | fed 最后一次推进 |
| 10:26:06.132（采样） | 48137（AutoTest finishing，10:26:06.202 打印） | **472054** | **471372** | **16384** | 0.383938 | 0.0426（队列 682 样本）+ 16384/3/16000=0.341 = 0.384，算术吻合；按 16384/48000=0.341 s 倒推，worker 从 **≈05.79** 起就没再 drain |
| 10:26:06.202 | 48138-48139 | | | | | AutoTest 进入 Finishing，停止对 `sawLine` 采样（`capture/autotest_subtitle.h:280-285`） |
| 10:26:06.327–06.339 | 48467-48469 | | | | | `SubtitleService::endRecording`：`recording=false`、`clearCurrentLine`（`subtitle_service.cpp:487-489`），状态变为 finishing |
| 10:26:06.569 | 48477 | **472054** | **471372** | **36864** | 0.810625 | 0.0426+0.768=0.8106，吻合；worker 仍被同一次 accept 阻塞 |
| 10:26:07.006 | 48478 | 484352 | 484352 | 0 | 0 | done，`rtfEwma= 2.05753` |
| 10:26:07.075 | 48481-48484 | | | | | cues=6，`currentLine= false`，FAIL |

推导：
1. 05.79 左右 worker 刚 drain 到 472054，`prepareFeed` 发布快照（received=472054、fed=471372），随后 `feed()` 调 `accept(first=471372, count=682)`（队列里只有这一个 682 样本的块，`live_asr_worker.cpp:327-332`）。
2. 这次 accept 让 `m_end=472054`，`m_end - keep = 472054 - 311552 = 160502 ≥ 160000`，**基线条件已经满足** → `decode(311552, 471552, forced=true)`。所以 `id 0` 的解码是在 **Live 期（停止前约 0.41 s）开始的**，并不是收尾 flush 时才做。
3. 这次 accept 一直阻塞到 06.569 之后：这段时间 `received/fed` 都没有变化，tap 积压从 16384 涨到 36864，能阻塞 worker 线程的只有 SenseVoice 的同步解码。
4. 估算解码耗时：`live_asr_worker.cpp:333-334` 的 `rtf = elapsedMs*16/count`，EWMA 系数 0.8/0.2。这次 accept 的 count=682；之后收尾还有 12298 样本，按 `feedChunkMs=200`（3200 样本）分成 4 次快速 accept（rtf≈0.02）；flush 时 `id 1` 的解码在 `collect(true)` 里完成，不计入 rtf。由 `0.8^4·(0.8·0.02+0.2·r) + 0.0118 = 2.05753` 解出 r≈24.9，所以 elapsed ≈ 24.9×682/16 ≈ **1.06 s**。结果约在 **10:26:06.85** 产出，和观察到的阻塞下限（≥0.78 s）以及 07.006 done 都吻合。（分块数是按代码推出来的，误差在 ±0.3 s 以内，不影响结论。）

### 1.4 结果被挡在哪里（代码证据）
`id 0` 约在 06.85 由 `collect(false)` → `onResults` 投递到 subtitle 线程（`subtitle/service/subtitle_session.cpp:173-199`）。此前 subtitle 线程已经处理了 06.327 投递的 `ServiceWorker::end` → `SubtitleSession::endRecording`（`subtitle_session.cpp:429-440`），把 `state` 设为 `Finishing` 并 `display(true)`。
- **闸门 1（会话层）**：`display()` 只有在 `state == State::Live` 时才显示（`subtitle_session.cpp:139`）。Finishing 状态下 `merger->onFinal` 照常写入文档（所以 SRT 里有这 5 条），但不会发出带文本的 `currentSplitChanged`。
- **闸门 2（服务层）**：就算发出来，`ServiceWorker::beginObs` 里的连接 lambda 在 `job` 不是当前作业或 `receiver->recording` 为 false 时会直接 return（`subtitle/service/subtitle_service.cpp:364`）；06.327 起 `recording` 已经是 false（:487）。
- **闸门 3（AutoTest）**：`sawLine` 只在 `State::Recording` 阶段按 100 ms 轮询累计（`capture/autotest_subtitle.h:280`），06.202 之后不再采样；判定 `ok = state->sawLine && ...`（:296）。
- 信号连接本身没有问题：obs 的 `currentSplitChanged → receiver` 是带上下文对象的自动连接，跨线程时为 Queued（:363），`lineTimer` 每 250 ms 发布（:250-253），AutoTest 也连接了 `currentLineChanged`（`autotest_subtitle.h:205`）。也不存在节流把非空行吞掉的情况：Live 期**从来就没有非空行**。

### 1.5 结论
- 前 5 条字幕既不是“在最后收尾才解码”，也不是“Live 期已解码完、被某处丢弃”。准确地说：**一次 10 s 强切解码在 Live 期开始（≈10:26:05.79），在 Live 结束后约 0.65 s 才完成（≈10:26:06.85），结果被上面三道正确的闸门按设计挡掉了。**
- 决定性因素依次是：① 音源 17.7 s 才开始，19.47 s 才出现语音；② 连续说话不到 500 ms 停顿，VAD 不收尾，必须等满 10 s 强切；③ D5=B 草稿关闭；④ SenseVoice 解码 10 s 音频约 1.06 s；⑤ 30 s 录制在 30.2 s 停止。19.47 + 10 + 1.06 ≈ 30.5 s，晚于停止时刻。
- 提交信息里“差 180 样本（471552−471372）”“10 s 定稿只在 flush 时交付”，都是把**阻塞前已发布的 `fed16k=471372`** 当成了“喂到的最远位置”。实际上，包含 471552 的那次 accept 当时正在解码。
- **按修复后的代码推演**：新条件 `m_end - keep + 512 ≥ 160000` 在 m_end ≥ 471040 时成立，也就是提前到上一次喂到 471372 的 accept（约 05.7x）就开始解码，只早了 1–2 个 tap 块（≤ 约 21–43 ms）。解码仍要约 1.06 s，结果约在 06.75–06.8 产出，仍然晚于 06.202（AutoTest 停止采样）和 06.327（服务丢弃），**同样内容复测仍会 `currentLine= false`**。见 P1-1。

## 2. 问题 1 逐项核查

### 2.1 `subrec_asr_capi.cpp:447-456` 的一帧（512 样本）容差
修复后的代码：
```
450  while (m_maxSegment > 0 && m_end - keep + kVadFrame >= m_maxSegment) {
451      const auto cut = std::min(keep + m_maxSegment, m_end);
452      const auto code = decode(keep, cut, true);
454      keep = cut;
```
| 核查点 | 结论 | 依据 |
|---|---|---|
| 连续说话是否被覆盖 | **覆盖范围极小，对现场问题无效** | 稳态连续说话时，基线在 m_end 达到 keep+maxSeg 的下一次 accept 就会切（每次 accept 只有一个 tap 块，约 341 个 16k 样本）。容差只是把切点提前不到一帧（≤32 ms 音频）。真正决定显示时间的是“语音起点 + 10 s + 解码耗时”，见 1.5 |
| 越界 | 无 | `cut ≤ m_end`，`decode` 读取 `m_pcm[begin-m_base, end-m_base)`（:411），m_pcm 覆盖 `[m_base, m_end)` |
| 重复切段 / 重叠 | 正常配置下无 | `m_decodedThrough = cut`（:417）；后续 VAD 自然收尾时 `begin = max(begin, m_base, m_decodedThrough)`（:437）会跳过已解码部分 |
| 首尾样本丢失 | 无 | 切点可能落在 VAD 未处理的尾部帧 `[m_vadThrough, m_end)` 内；裁剪用 `keep = min(m_vadThrough, max(keep, m_decodedThrough))`（:457），会把这部分保留给 VAD 继续处理，不丢样本 |
| **切点前进性** | **缺陷（P2-1）** | 当 `m_maxSegment ≤ kVadFrame`（`vad_max_segment_ms` 取 1–32）时，`m_end - keep` 降到 0 以后条件 `0 + 512 ≥ m_maxSegment` 仍然成立，`cut = m_end = keep`，于是对零长度区间反复 `decode`，`keep` 不再前进 → 死循环，`m_results` 无界增长 |
| D5=B | 不违背 | 改动只在定稿强切路径，不涉及流式草稿开关和参数；草稿关闭时仍等同 A。但需要注意：在 D5=B 默认关闭草稿的前提下，“Live 期一定能看到 currentLine”本身依赖语音时长和解码延迟，30 s 冒烟用 `sawLine` 做硬判据很脆弱（并入 P1-1 的修复要求） |
| 段长 | 可接受 | 强切段最多比 maxSegment 短 511 样本；`forced_cut=1` 的语义不变 |

离线探针（`.tmp_newui_fix_probe/`，用 `git archive` 导出 84c3888 副本，fake 引擎，g++ 14）：
- `capi_vad_max_segment_emits_before_frame_boundary`：修复版 PASS；把 `subrec_asr_capi.cpp` 换回基线后 FAIL（`test_capi.cpp:410: CHECK failed: available == 1`）。说明这条用例能区分基线和修复，但它只验证“容差”机制本身。
- `probe_max_32`（`vad_max_segment_ms=32`，一次喂入 4096 样本）：基线 0.1 ms 返回，产出 8 个定稿；**修复版 accept 不返回**，3 s 被 timeout 杀掉（rc=124）；加 `ulimit -v 2GB` 时约 6.7 s 耗尽内存，以异常退出。`probe_max_16` 结果相同。`probe_max_1000` 两版一致（3 个定稿）。
- 可达性：`validConfig`（:134-144）只要求 `vad_max_segment_ms >= 0`，公开 C ABI 可以直接传入 1–32；SubRec 服务端把 `asr/maxSegmentMs` 钳到 ≥100（`subtitle_service.cpp:389`），所以产品默认路径到不了。定级 P2。

### 2.2 `subtitle_service.cpp` 的 `publishPendingLine()` / `clearCurrentLine()`
**线程归属与信号队列：通过。**
- `ServiceState` 是 `SubtitleService` 的子对象，在 GUI 线程（:195、:377）；`lineTimer` 是它的子对象（:195、:250-254）。`confirmed/tentative/pending*` 只在 GUI 线程读写。
- runner（:204 `moveToThread(&thread)`）的 `stateChanged/jobFailed/currentSplitChanged/levelChanged` 都以 `this`（ServiceState）为上下文连接（:206、:220、:235、:243），跨线程自动为 Queued，lambda 在 GUI 线程执行。
- OBS 会话在 subtitle 线程创建（:353）。`currentSplitChanged` 以 `receiver` 为上下文（:363），`finished/failed` 直连 `ServiceState` 成员槽（:360-361），都是 Queued；`stateChanged` 由会话线程 `QMetaObject::invokeMethod(receiver, ..., Qt::QueuedConnection)` 转发（:355-359）。
- `clearCurrentLine()`（:308-313）在 GUI 线程同步发出 `currentLineChanged`，与 `publishPendingLine()`（:303-307）互斥，不存在数据竞争。

**清空语义：** 各路径逐一核对如下。

| 路径 | 位置 | 修复后行为 | 结论 |
|---|---|---|---|
| 新作业 | :467 `beginRecording` | 清 pending 和已发布行 | 完备 |
| splice | 会话 `onBoundary → display(true)`（`subtitle_session.cpp:201-211`）发空 split → :365-367 立即清 | 立即清（基线要等 ≤250 ms） | 完备 |
| L2+ | :246（legacy `levelChanged`） | 立即清 | legacy 完备；OBS 按 D4=A 不发 L2，不适用 |
| done | :265-271 `finished`；:210-214 runner `state ≥ 3` | 清 | 完备 |
| failed | :287-302 `obsFailed`；:220-234 `jobFailed` | 清 | 完备 |
| cancel | :542-548 `cancelCurrent` | 立即清；OBS 同时 `recording=false` 挡住迟到行 | OBS 完备；legacy 迟到的 split 仍可能在 `jobFailed(JobCancelled)` 到达前短暂重新填入 pending（:235-242 没有 recording 闸门，基线已如此） |
| 录制结束 | :489 `endRecording` | **对 legacy 也清**（基线只清 OBS） | 改变了 legacy 语义，见 P3-4 |
| poison 段（非致命） | :222-227 | 清当前行 | 改变了 legacy 语义，见 P3-4 |
| `shutdown()` | :550-559 | **不清**；`recording=false` 后 pending/confirmed 保留最后一行，`lineTimer` 仍在运行 | 遗漏，见 P3-5 |

**竞态：** 修复后，Live 期结束后迟到的定稿被 :364 的 recording 闸门和会话层 :139 的 Live 闸门丢弃。语义一致，也正是 1.4 中的闸门 2 和闸门 1；修复没有改变这一点，因此对现场失败无效。另外，OBS 的 lagging 状态下 `merger->current()` 不受影响，当前行照常显示（D4=A 下没有 L2），与基线一致。

结论：这部分是**正确的重构加清空补强**，线程安全没有问题，但和现场失败的根因无关。

## 3. 问题 2 逐项核查（退出期 qwindows.dll 0xc0000005）

### 3.1 现场与基线机理
- 日志 48485-48486（10:26:07.075）：`[App] aboutToQuit`，`app.exec returned 4`。48487-48506：10:26:07.103–07.113 共 10 次 `create: CreateWindowEx failed` / `Failed to create platform window for QQuickWindowQmlImpl(0x1221b1be620, name="mainWindow")`。48507-48510：`windowsProc: No Qt Window found for event 0x81 (WM_NCCREATE) / WM_NCCALCSIZE / WM_SIZE / WM_MOVE, hwnd=0x30820`。随后事件日志记录 07 秒 qwindows.dll 访问违例。
- 基线 main.cpp：`taskbarOverlay` 声明在引擎作用域外（`main.cpp:1278`），在 `:1463` 挂到 mainWindow；`app.exec()` 返回后只解绑了 `windowController`，`{}` 结束时 `QQmlApplicationEngine` 析构（:1371-1530），销毁 mainWindow。
- 基线 `TaskbarCreatedFilter::nativeEventFilter` 对**每条** `windows_generic_MSG` 都会执行 `hwndFor()` → `window->winId()`。Qt 6 的 `QWindowPrivate::destroy()` 先把 `platformWindow` 置空，再 `delete` 平台窗口；`DestroyWindow` 期间同步派发的消息进入原生过滤器时，`winId()` 发现 `platformWindow == nullptr`，就会调用 `create()` 重建窗口——这和“10 次 CreateWindowEx 失败 + 对一个没有 Qt 窗口的 hwnd 收到 WM_NCCREATE”完全吻合。基线的 `eventFilter` 在 `PlatformSurface`（包括 `SurfaceAboutToBeDestroyed`）时也会调 `winId()`。
- 这个推断和日志模式高度一致，但**没有 dump 调用栈确认**（`appSubRec.exe.20288.dmp` 留在 PC3）。

### 3.2 修复后各道防线是否有效
| 防线 | 位置 | 是否有效 | 说明 |
|---|---|---|---|
| `hwndFor()` 先判断 `window->handle()` | `shell/taskbar_overlay.cpp:130-135` | **有效（核心）** | 销毁期间 `handle()` 已为空，直接返回 nullptr，不会再调 `winId()`/`create()` |
| 原生过滤器先判断窗口是否还挂着 | :110、:114、:118 | 有效 | 解绑后 `window` 为空，直接 return false；TaskbarButtonCreated 也要求 `handle()` 非空 |
| main.cpp 在引擎析构前解绑 | `main.cpp:1521-1528` | 有效 | `attachWindow(nullptr)`（:238-254）会 `removeEventFilter` 并把 window 置空；原生过滤器仍然注册，但因为 window 为空已无作用 |
| `SurfaceAboutToBeDestroyed` 只清 `haveHwnd` | :294-299 | 有效 | 不再在销毁通知里取 winId |
| `WinIdChange`/`SurfaceCreated` 要求 `handle()` 非空 | :300-310 | 有效 | 不会强制建窗 |
| `QPointer<QWindow>` | :86、析构 :214-218 | 有效 | 窗口先于 overlay 销毁时不会再对悬空指针调用 `removeEventFilter`（基线是裸指针，存在 UAF） |
| `QCoreApplication::closingDown()` 守卫 | :110、:132、:152、:240-245、:256-259、:301、:307 | **无效** | Qt 6.8.2 实测（探针 `qt_probe/closing.cpp`，offscreen）：aboutToQuit、exec 返回后、窗口作用域析构（SurfaceAboutToBeDestroyed）时都输出 `closingDown=0`。`is_app_closing` 要到 `~QCoreApplication` 才置位，而 AutoTest 在 :1545 `_Exit`，根本不会走到那里。见 P3-1 |
| attach 时不再强制 `winId()` | :260 | 合理 | 和 `capture_exclusion.cpp:113-116` 的约定一致；隐藏启动时首次 apply 推迟到 SurfaceCreated |

### 3.3 是否彻底阻止 aboutToQuit 后反复重建 mainWindow
- 对**已知路径**（TaskbarOverlay 的 Qt 事件过滤器 + 原生过滤器）：修复后在 Windows 上不会再调用 `create()`，有 `handle()` 守卫和解绑两道独立防线。代码审查判断能阻止重建。
- 其他可能对 mainWindow 调 `winId()` 的代码：`CaptureExclusion` 只在 `SurfaceCreated` 或 `handle()` 非空时 apply（`shell/capture_exclusion.cpp:113-116,135-141,153-154`）；`HotkeyController` 不调 `winId()`；FloatingBar 是另一个窗口。没有发现第二条重建路径。
- 悬空指针：overlay 本身无（QPointer + 析构里 removeEventFilter，`removeNativeEventFilter` 前判断 instance）；`nativeFilter` 的 `owner_` 随 Private 一起销毁，析构时先注销再 delete，顺序正确。
- D4=A：没有改 `subtitle_service.h`、QML 和任何冻结属性；新 UI 的 overlay 状态映射（`main.cpp:1291-1298`）没变。**没有破坏。**
- 残余风险：Windows 分支没有在任何自动化环境执行过（P2-3），根因没有 dump 佐证；关闭条件是 PC3 新 UI 冒烟复测 ≥3 次退出无 `CreateWindowEx failed`、无 WER 1000，并用 dump/WinDbg 确认旧崩溃栈落在 `QWindow::create` 且被 `TaskbarCreatedFilter` 调用。

## 4. 问题 3：回归单测与冻结边界

### 4.1 新增单测是否覆盖真实根因
| 用例 | 位置 | 在基线上的结果 | 是否覆盖现场失败路径 |
|---|---|---|---|
| `capi_vad_max_segment_emits_before_frame_boundary` | `tests/asr_host/test_capi.cpp:389-415` | **FAIL**（实测，:410） | 只覆盖“差 180 样本”这一误判；不涉及解码延迟跨过停止时刻 |
| `session_obs_nonstream_final_updates_current_split` | `tests/subtitle_service/session_tests.cpp:329-341` | 应 PASS（源码推断：`subtitle_session.cpp` 未改，`finalOnAccept` 只是新加的 fake 开关，基线会话层本来就会在 Live 期为定稿发 split） | 否，验证的是既有行为 |
| `obs_vad_final_updates_current_line_and_clears_on_splice` | 同文件 :343-363 | 应 PASS（基线 pending 也会经 250 ms 定时器发布；splice 的空 split 也会被发布） | 否 |
| `obs_vad_final_current_line_clears_on_end_failure_and_cancel` | 同文件 :365-407 | 基本 PASS；只有 action 1 在 :386 的**立即** `QCOMPARE(currentLine, "")` 会在基线上失败（基线要等 ≤250 ms 定时器） | 否；末尾“late final”子用例只验证结束后为空，不验证 Live 期有没有显示 |
| `destroyed attached window is cleared safely` | `tests/ui/taskbar_overlay_tests.cpp:111-120` | 基线为 UAF（裸指针 `removeEventFilter`），无 ASAN 时不一定崩 | 部分覆盖（QPointer），和 Windows 销毁消息路径无关 |
| SurfaceAboutToBeDestroyed / WinIdChange 不重取 | 同文件 :121-140（`#ifdef Q_OS_WIN`） | 基线会强制 `winId()` 建窗并 acquire，可区分 | **CI 不执行**：`tests/ui` 只作为 `SUBREC_BUILD_NEW_UI=ON` 加 `SUBREC_BUILD_LIFECYCLE_TESTS=ON` 时的 ExternalProject `subrec_ui` 构建（`CMakeLists.txt:143-163`，标签只有 `ui`）。CI 的 `build/ci-tests` 没开 NEW_UI（`windows-build.yml:262-268`），`ci-subtitle-ui` 只构建 `appSubRec`（:323-335），ctest 只跑 `build/ci-tests -L ^ci$`（:289）。另外也没有模拟“原生过滤器在 `DestroyWindow` 期间收到消息”这一真正的崩溃路径 |

服务/会话用例本次没有离线构建（需要 Qt6 + FFmpeg 头的完整 subtitle 构建，代价太大），以上“基线结果”是按源码 diff 推断：`subtitle_session.cpp`、`live_asr_worker.cpp` 在 b058087..84c3888 之间都没有改动。

**结论**：两个根因都没有被“在真实失败路径上先红后绿”的回归测试锁住。问题 1 缺少“定稿解码在 Live 期开始、在 endRecording 之后才完成”的确定性用例（例如让 fake 后端在 accept 内延迟到 endRecording 之后再出定稿，并断言 AutoTest 判定或服务行为符合预期）。问题 2 的 Windows 用例不在 CI 中运行。分别见 P2-2、P2-3。

### 4.2 冻结边界与 legacy
- `git diff --name-only b058087 84c3888 -- 'subtitle/*.h' 'subtitle/**/*.h' 'tools/asr_host/src/*.h' '*audio_tap.h' '*engine_fake.h' '*.qml' 'qml/**' 'ui/qml/**'` → **0**。`tests/subtitle_runtime/fake_asr_backend.h` 是测试替身，不在冻结模式内；它新增的 `finalOnAccept` 默认 false，不影响既有用例。
- `tools/asr_host/capi/subrec_asr_capi.cpp` 只改 `advance()` 的 4 行；`subrec_asr_capi.h` 的 ABI 不变；legacy 宿主 `tools/asr_host/src/*` 0 改动。
- legacy（`asr/pipeline=legacy`）共用 `ServiceState`，有以下语义变化：endRecording 时清当前行（:489，基线只清 OBS）、poison 段清当前行（:224）、runner `state ≥ 3` 清当前行（:213）、空 split 立即清（:237-240）。这些都偏保守、无害，但属于对“伪流式冻结回归清单”所覆盖行为的改动，没有配套 legacy 用例，见 P3-4。
- main.cpp 的改动只在 `SUBREC_HAS_SUBTITLE && SUBREC_HAS_NEW_UI && useNewUi` 下生效，旧 UI 路径字节级不变。

## 5. 问题清单

### P1-1 问题 1 根因误判，修复对现场失败无效
- **位置**：`tools/asr_host/capi/subrec_asr_capi.cpp:450-455`（修复主体）；提交信息第 1 条；证据见第 1 章（日志 47067、48137、48467-48469、48477、48478、48482-48484 行，`record.subrec.json` 的 segments[0]）。
- **原因**：`id 0` 的 10 s 强切在基线代码里已于 ≈10:26:05.79（Live 期）在 `accept(471372, 682)` 内触发。`fed16k=471372` 只是阻塞前已发布的值（`live_asr_worker.cpp:332-335,318`），不是“差 180 样本没切”。真正的阻断是：音源 17.7 s 才开始（48291、29959 行），连续说话必须等满 10 s 强切，D5=B 没有草稿，SenseVoice 解码约 1.06 s，结果在停止后才到达，被 `subtitle_session.cpp:139`、`subtitle_service.cpp:364`、`autotest_subtitle.h:280` 三道闸门按设计挡掉。容差最多提前约 32 ms 音频，同样内容复测预计仍然失败。
- **修复要求**：
  1. 更正提交说明和任何 PC3 结论文档中的根因描述，不得再以“差 180 样本 / 只在 flush 交付”作为问题 1 已修复的依据。
  2. 冒烟必须使用受控音源：由 `tools/run_obs_shortfall_matrix.ps1` 在开始录制前播放已知测试音频（语音从 0–2 s 内开始，句间停顿 ≥ 500 ms），或在开始录制前确认系统音频已在播放；同时让 `SUBREC_AUTOTEST_RECORD_MS ≥ 首句开始 + maxSegmentMs + 解码预算(≥2 s) + 250 ms`。不要依赖 CloudMusic 等环境音。
  3. 如果产品要求“连续长句也要在 Live 期尽快出字”，需要书面决策后再改：例如为 Live 显示单独设更短的强切上限，或在冒烟配置里打开 D5 草稿（`asr/streamModelId`），这会改变 D5=B 的默认值，必须由用户拍板，不能在修复提交里顺手改。
  4. 增加确定性回归：fake 后端在 accept 中延迟出定稿，使定稿在 `endRecording` 之后才到达，断言服务不发布该行、AutoTest 输出可区分的失败原因（例如 `noFinalDuringLive`），以免和“信号断链”混淆。
  5. 在 PC3 新 UI 下复测 T1/G1 30 s（受控音源）≥3 次，`currentLine= true` 才能关闭。
  6. 512 容差可以保留（修好 P2-1 之后），但不得把它当成问题 1 的修复。

### P2-1 新强切循环在小 maxSegment 下死循环、内存无界增长
- **位置**：`tools/asr_host/capi/subrec_asr_capi.cpp:450-455`；`validConfig` :134-144（:142 只要求 `vad_max_segment_ms >= 0`）；`load` :205-206。
- **原因**：`m_maxSegment ≤ kVadFrame`（`vad_max_segment_ms` 为 1–32）时，`m_end - keep` 为 0 之后条件仍然成立，`cut == keep`，对零长度区间无限 `decode`，`m_results` 无界增长。探针：基线 0.1 ms 返回 8 个定稿；修复版 3 s 超时（rc=124），在 2 GB 内存上限下约 6.7 s 内存耗尽。服务端钳制 ≥100 ms 后不可达，但公开 C ABI 可以直接触发。
- **修复要求**：循环条件加上 `cut > keep` 的前进保证（例如 `if (cut <= keep) break;`），或者把容差改成 `std::min(kVadFrame, m_maxSegment - 1)`；同时在 `validConfig` 里拒绝 `0 < vad_max_segment_ms*16 ≤ 512`（返回 `SUBREC_ASR_E_INVALID_ARGUMENT`）。补一条 `vad_max_segment_ms=32` 的 CAPI 回归用例（超时 15 s 内必须返回且没有零长定稿）。

### P2-2 问题 1 的回归测试没有复现真实失败路径
- **位置**：`tests/asr_host/test_capi.cpp:389-415`；`tests/subtitle_service/session_tests.cpp:329-407`；`tests/subtitle_runtime/fake_asr_backend.h:28,67-70`（`finalOnAccept`）。
- **原因**：CAPI 用例只锁住了“差 180 样本”这一误判；3 条服务/会话用例里的 fake 后端在 accept 时**立刻**出定稿，等于默认“Live 期内一定有定稿”。所以它们在基线上基本也能通过（只有 :386 的立即断言依赖修复），没有任何一条用例能在基线上复现 PC3 的 `currentLine= false`。
- **修复要求**：按 P1-1 第 4 点补“定稿迟于 endRecording”的确定性用例；再补一条“Live 期内定稿必须在 ≤ 250 ms + 一个 tick 内使 `currentLine` 非空，并能被 AutoTest 的 `sawLine` 逻辑观察到”的端到端用例（可以复用 `autotest_subtitle.h` 的判定逻辑）。每条用例都要先在基线上验证为红，并在提交说明里写明。

### P2-3 问题 2 的 Windows 回归在 CI 中不编译、不运行，也没有覆盖真正的崩溃路径
- **位置**：`tests/ui/taskbar_overlay_tests.cpp:121-140`（`#ifdef Q_OS_WIN`）；`CMakeLists.txt:143-163`（`tests/ui` 只在 `SUBREC_BUILD_NEW_UI` 下作为 ExternalProject，标签 `ui`）；`.github/workflows/windows-build.yml:262-268,289,323-335`。
- **原因**：CI 唯一的 ctest 步骤跑的是 `build/ci-tests -L ^ci$`，该构建没有开 NEW_UI；`ci-subtitle-ui` 只构建 `appSubRec`。所以 Windows 分支从来没有执行过，Linux 上也不会编译。用例只向一个从未建过窗的 `QWindow` 手动 `sendEvent`，没有覆盖“窗口销毁时 `platformWindow` 已置空、原生过滤器在 `DestroyWindow` 派发的消息里取 `winId()`”这条真实路径。
- **修复要求**：在 CI 中增加一个 Windows 步骤，构建并运行 `taskbar_overlay_tests`（或把它纳入 `ci` 标签集）；新增用例：真实 `create()` 一个 `QWindow` 并 attach，然后 `destroy()`/delete，断言期间 `QWindow::handle()` 保持为空、窗口没有被重新创建（可以用 `PlatformSurface/SurfaceCreated` 计数器）。PC3 复测要求见 3.3。

### P3-1 所有 `closingDown()` 守卫在崩溃窗口内无效
- **位置**：`shell/taskbar_overlay.cpp:110,132,152-153,240-245,256-259,301,307`。
- **原因**：Qt 6.8.2 实测，aboutToQuit、exec 返回后、窗口析构期间 `closingDown()` 都是 0；AutoTest 在 `main.cpp:1545` `_Exit`，永远不会置位。这些分支给人“已防住退出期”的错觉；`attachWindow` 里 “同一窗口但 closingDown 时仍重新 attach”（:240-245）这种写法还让语义更难懂。
- **修复要求**：删掉这些守卫，或者换成真正有效的状态（例如在 `aboutToQuit` 里显式 `taskbarOverlay.attachWindow(nullptr)`），并在注释里写明 `handle()` 守卫才是防线。

### P3-2 main.cpp 解绑和挂接的宏条件不对称
- **位置**：挂接 `main.cpp:1451-1463`（只要求 `SUBREC_HAS_NEW_UI`）；解绑 :1521-1528（要求 `SUBREC_HAS_SUBTITLE && SUBREC_HAS_NEW_UI`）。
- **原因**：`SUBREC_BUILD_NEW_UI=ON` 加 `SUBREC_BUILD_SUBTITLE=OFF` 是合法的 CMake 组合（`CMakeLists.txt:16,20`），这时新 UI 默认启用但不会解绑，只能靠 `handle()` 守卫兜底。`useNewUi` 在两个分支里都有定义（:1396/:1404）。
- **修复要求**：去掉外层 `#if defined(SUBREC_HAS_SUBTITLE)`，只保留 `#ifdef SUBREC_HAS_NEW_UI`，和挂接一一对应。

### P3-3 用 `hotkeyController.attach(nullptr, nullptr)` 解绑有副作用
- **位置**：`main.cpp:1525`；`ui/backend/hotkey_controller.cpp:69-96`。
- **原因**：`attach()` 在退出期还会重新打开 `ui.ini`、解析三组绑定、`emit bindingsChanged()`，非 AutoTest 时会经 :1485-1486 的连接回调 `trayPtr->setShortcutTexts(...)`。功能上无害，但退出期多了设置读取和托盘菜单更新。
- **修复要求**：提供只做 `removeEventFilter`/断开连接的 `detach()`，或者在 `attach()` 里对 `window == nullptr && hotkeys == nullptr` 提前返回。

### P3-4 legacy 管线的当前行语义被顺带改动
- **位置**：`subtitle/service/subtitle_service.cpp:213`（runner `state ≥ 3`）、:224（poison 段）、:237-240（空 split 立即清）、:489（endRecording 对 legacy 也清）。
- **原因**：D2 要求新旧并存、legacy 行为冻结到 PC3 结束。这些改动方向是对的，但没有 legacy 回归用例（`subtitle_d_service_*` 里没有断言“endRecording 后 legacy 当前行为空”的用例），而且 legacy 在 finishing 阶段 runner 仍可能发非空 split（:235-242 没有 recording 闸门），会出现“先清空、再被填回”的闪烁。
- **修复要求**：要么把这几处限定为 `currentObs`，保持 legacy 字节级行为；要么补 legacy 用例，并在 :235-242 也加上 `recording` 闸门，同时在 PR 说明中列出对 legacy 的行为变化。

### P3-5 `shutdown()` 没有清当前行
- **位置**：`subtitle/service/subtitle_service.cpp:550-559`。
- **原因**：录制中直接退出时，`recording=false` 但 `pending*/confirmed/tentative` 保留，`lineTimer` 继续运行，属性仍是最后一行，和“所有终止路径都清空”的提交描述不一致。
- **修复要求**：在 `s->closing = true` 之前调用 `s->clearCurrentLine()`，并停止 `lineTimer`。

### P3-6 OBS 管线没有逐条定稿诊断日志，是本次误判的直接原因
- **位置**：`subtitle/service/subtitle_session.cpp:173-199`（`onResults`）、:137-147（`display`）；`subtitle/runtime/live_asr_worker.cpp:322-339`（`feed`）。
- **原因**：现场日志里没有任何定稿到达、解码起止或 `currentSplitChanged` 的记录，只能靠 `fed16k` 冻结和 `rtfEwma` 反推解码耗时，于是把“正在解码”误读成“差 180 样本没切”。
- **修复要求**：增加 `[SubDiag:obs] final job= id= begin16k= end16k= forced= decodeMs= utcMs= state= shown=`（每条定稿一行），在 `feed()` 单次 accept 超过 200 ms 时记一条 `slowAccept`，AutoTest 再输出首次 `currentLineChanged` 的 utcMs。

## 6. 复核记录
- 日志关键行：28、84、132、28248、29959、31939、47067、48137-48139、48291、48467-48469、48477-48486、48487-48510。
- 代码基准：快照 `files/`（84c3888），基线比对用 `files/tools/asr_host/capi/subrec_asr_capi.BASE.cpp`（和 `git show b058087:` 逐字一致）；`subtitle_merger.cpp`、`engine_sherpa.cpp`、`hotkey_controller.cpp`、`capture_exclusion.cpp`、CMake/CI 文件用 `git show 84c3888:` 只读查看。
- 探针目录 `/workspace/claude-run/work/.tmp_newui_fix_probe/`：`build.sh`、`src_fix/src_base`（git archive 副本）、`out_fix/out_base`（CAPI fake 引擎与 `asr_capi_tests`）、`probe_capi.cpp`（小 maxSegment 探针）、`qt_probe/closing.cpp`（closingDown 语义）、`run_*`/`fix*_*.txt`（运行输出）。没有修改任何仓库、快照或 PC3。
- 未执行：subtitle 服务/会话测试的完整 Qt+FFmpeg 构建（见 4.1 说明）；Windows 侧行为只能靠源码和日志模式推断，必须在 PC3 复测确认。
