# T24 F8 观测埋点：接口约定（只记录，不改判据）

状态：T23 前接口约定（Claude 终端，2026-12-16），交 Codex 终端实现（模块 C-1 / C-2 / C-3），Claude 审查。
**2026-12-17 修订**（依据用户原话，见 §7）：补 P2-1（kill 与 Trail 不受行数上限影响，§1.5）、P2-2（宿主周期累计 summary，§2.1），
一并纳入部分 P3（§6），修正 §0 的时钟读取次数笔误。修订后的实现由 Codex 以补丁提交完成（C-1/C-2/C-3 补丁）。
依据：用户前提 2「F8 现在不改判据，T24 只加记录，验证候选判据：连续两次超过 10 s，且流式水位不推进」；
Codex 调研 `overload-adaptation-report.md` §2.1、§2.3、§6 第 1–2 条（仓库外）；T22 报告 T22-05 / U2；`interface-contract.md` §5、§9、§10。
U2 已批准（2026-12-16，「8个点全部同意」，选 (b)）：判据改不改交给 T25，在 T24 低配机实测之后再定。在此之前 F8 判据不变，本文的埋点就是 T24 记录、T25 决策所依据的数据来源。

## 0. 硬约束

1. **行为零变化。** F8 判据（`streamLagSec > 10`、本轮看门狗 `Ok`、`!streamKilled`）、降级规则与数值（O15 §5.4 / d-3，前提 1）、
   阈值、重启预算、`setReason` 首因语义一律不改。新代码只读状态、只写日志，任何分支都不能改变 tick 的返回路径或迁移结果。
2. **不改冻结头文件。** 新状态只放在 `.cpp` 里的 `Job` / `RunnerState`（runner）和 `HostRuntime` 的 `.cpp` 局部变量里。
   `subtitle/**/*.h`、`tools/asr_host/src/*.h`（包括 `stream_channel.h`）一律不动。`StreamChannel` 已有的
   `position16k()` / `begin16k()` / `utterance()` 足够用。
3. **不改既有日志行格式。** `[SubDiag:stream] kill`、`[SubDiag:load]`、`[SubDiag:finish] level`、`[SubDiag:stream]` 摘要行保持原样，
   只新增行（`pseudo-stream-freeze.md` §1.2 第 4 条允许新增诊断行）。
4. **流式未启用时不出新行。** 包括 `asr/streamModelId` 为空、旧宿主、回退之后。基线日志逐行不变。
5. **开销。** runner 每 tick（约 1 Hz）只做 O(1) 工作，用固定 16 格环形缓冲，不在稳态分配内存、不加锁；只有要输出时才格式化字符串。
   宿主每步多读**两次**单调时钟（step 前后各一次，见 §2；周期 summary 复用 step 之后那次读数，不再增加读取）。
   行数上限（2026-12-17 修订，见 §1.5、§2.2、§7）：
   - runner：每个 Job 的**普通行**（`over`/`end`）上限 600，到上限时输出一行 `capped`；`event=kill` 与 Trail **不计入上限，也不受 `capped` 影响**。所以每个 Job 最多 600 + 1 + 1 + 1 = 603 行。
   - 宿主：每次 open 的**明细行**（`jump`/`slowStep`）上限 600，第一次因上限被压掉时**立即**输出一行 `stream capped`；周期与最终 `stream summary` 不计入上限。

## 1. 主进程 runner（C-1，`subtitle/service/subtitle_job_runner.cpp`）

### 1.1 新增状态（`.cpp` 内）

| 名称 | 位置 | 语义 |
|---|---|---|
| `streamUptoAdvanceMs` | `RunnerState` | 最近一次**因 stream 消息**使 `streamUpto` 变大的 `clock.nowMs()`。只在 `streamReady` 回调里更新；`resetStreamOrigin()` 的起点修正**不算**推进。`launch()` 与新 Job 激活时清零 |
| `f8Ring` | `Job` | `std::array<F8Sample,16>` + 写指针。每个非 finishing 的 tick 写一格（无论 `streamLagSec` 有没有值） |
| `F8Sample` | `.cpp` 结构体 | `nowMs`、`gen`（hostGen）、`valid`、`why`（无值原因，见 1.2）、`lagSec`、`upto`（streamUpto）、`committed`、`verdictOk`（`watchdogChecked && verdict == Ok`）、`level` |
| `f8OverStreak` | `Job` | 同一 `gen` 内连续「有值、> 10 s、`verdictOk`」的 tick 数；不满足或换代就清零 |
| `f8InBand` / `f8BandStartMs` | `Job` | 当前是否处在 `streamLagSec > 3` 的超线段，以及该段的起点 |
| `f8Lines` | `Job` | 本 Job 已输出的普通 `[SubDiag:streamF8]` 行数（`over`/`end`，上限 600）。`kill` 行、`capped` 行和 Trail 都不计入（§1.5） |

### 1.2 无值原因 `why`（按 tick 里判断有值的顺序，取第一个不满足的条件）

`inactive`（`!streamActive`）、`disabled`（`j.streamDisabled`）、`level`（不在 L0）、`paused`、`notOpened`（`!opened`）、`grace`（宽限期内）。
有值时为空串。finishing 的 tick 不采样，与现有代码一致。

### 1.3 采样点与输出

采样点在 `tick()` 里：算出 `streamLag` 之后、F8 的 `if` 之前（`subtitle_job_runner.cpp` 中 `LoadSample fed = s;` 一带）。
输出位于原 F8 判定**之前**，判定本身保持原样。

**行 1：`[SubDiag:streamF8]`**（qInfo，空格分隔的 key=value；数值用 `.` 作小数点）

| 何时输出 | `event` |
|---|---|
| 有值且 `> 3 s` 的每个 tick（超线段内逐秒；一段最多十几行，因为 10 s 后会走 L1 或 F8） | `over` |
| 本 tick 原 F8 条件成立（马上就要 kill） | `kill`（这一行替代当 tick 的 `over` 行，输出在既有 `[SubDiag:stream] kill` 行之前） |
| 超线段结束：首次回到 `≤ 3 s`、变成无值或换代 | `end`（2026-12-17 注明，P3-3：流式 fault、F8 kill 或其他回退使本 Job 的流式被禁用之后，按 §0 第 4 条不再出新行，所以这时**不出** `end`。换代后重新加载流式的情况仍出 `end`。分析端把没有 `end` 的超线段记为「被回退截断」，时长为 null） |
| 普通行达到 600 行上限 | `capped`（只输出一次；`kill` 行不会变成 `capped`，见 §1.5） |

字段：

| 字段 | 含义 |
|---|---|
| `utcMs`、`job`、`gen`、`level` | 同既有行；`gen` 为 `hostGen` |
| `lag` | `streamLagSec`（3 位小数）；`end` 行可为 `none` |
| `why` | 无值原因（只在 `end` 行可能非空） |
| `bandMs` | 本超线段已持续的毫秒数（`nowMs − f8BandStartMs`） |
| `overStreak` | 见 1.1 |
| `upto`、`committed` | 本 tick 的 `streamUpto`、`j.committed` |
| `dUpto`、`dCommitted` | 与上一个**同代**样本之差；上一样本不同代或不存在时为 `-1` |
| `sinceAdvanceMs` | `nowMs − streamUptoAdvanceMs`；本代从未推进过时为 `-1` |
| `tickGapMs` | 与上一样本的时间差（用来识别「缺拍」） |
| `verdict` | `ok` / `hung` / `decodeTimeout` / `loadTimeout` / `unchecked` |
| `f8` | 原判据在本 tick 是否成立（0/1），也就是生产行为 |
| `cand` | **候选判据的影子评估**，见 1.4 |

**行 2：`[SubDiag:streamF8Trail]`**：只在 `event=kill` 时输出一行，内容是环形缓冲里最近 16 格（按时间升序）的紧凑 JSON：
`job=<id> gen=<g> samples=[{"dt":-15012,"v":1,"why":"","lag":4.10,"u":160000,"c":225600,"ok":1,"lv":0,"g":1},…]`。
`dt` 是相对 kill 时刻的毫秒数。离线分析靠它还原 kill 前 15 s 的水位推进史。
`g` 是该格的 `hostGen`（2026-12-17 追加，P3-8）：环形缓冲可能跨过一次宿主重启，离线计算停滞时长时只取与 kill 同代（`g == gen`）的那段后缀。
其他键与顺序不变（紧凑 JSON 由 Qt 按键名排序输出，分析端按键取值，不依赖顺序）。

### 1.4 候选判据的影子评估 `cand`

候选判据（前提 2）：同一 `gen` 内**连续两次**有值的 `streamLagSec > 10`，两次 `verdictOk`，且两次之间 `upto` 没有推进（`dUpto == 0`）、`committed` 在推进（`dCommitted > 0`）。

现行判据在**第一次** > 10 就会 kill，并禁用本 Job 的流式。所以生产环境里候选判据需要的「第二次」样本永远不存在，kill 之后的数据也不能拿来补（Codex 调研 §6 第 2 条）。
因此影子评估只在 kill 时刻给出分类，配合 Trail 做离线推断：

| `cand` 值 | 条件（kill tick 上） | 含义 |
|---|---|---|
| `fire` | `overStreak ≥ 2` 且候选判据其余条件都满足 | 候选判据此刻也会杀（现行判据下实际不会出现，保留这个值以防将来行为变化） |
| `stalled` | `dUpto == 0 && dCommitted > 0 && verdictOk`，而且 `sinceAdvanceMs ≥ tickGapMs` | 水位已经停住。如果下一拍还是这样，候选判据大约晚 1 个 tick 也会杀，**这次 kill 在候选判据下大概率仍会发生** |
| `progress` | `dUpto > 0`（不含起点修正），或 `sinceAdvanceMs < tickGapMs` | 水位还在推进，**候选判据此刻会清零重来**。这次 kill 在候选判据下属于「慢而未死」，是 T22-05 所说的误杀候选 |
| `na` | 其余情况（上一样本不同代、刚换代、缺数据等） | 无法判断 |

T24 的验证口径（交 C-3 统计）：所有 `event=kill` 中 `progress` 的占比就是「候选判据可避免的 kill」的上界估计；`stalled` 的 kill 再看 Trail 里水位停滞了多久（真卡死时会持续到 kill）。
这只是推断。要验证真正的两次采样，需要 F8 只记录不杀，这会改变测试包里的行为，列为**可选批准项**（规划 §4 的 B5），默认不做。

### 1.5 行数上限与 kill 保留（2026-12-17 修订，P2-1）

原约定没有区分行的种类，600 行用完后 `event=kill` 与 Trail 也被压掉。kill 是 T24 最关键的样本，所以改成下面的规则：

1. **计数**：`f8Lines` 只计普通行 `over`/`end`。`kill` 行、`capped` 行、Trail 都不计入。
2. **普通行的上限**：已输出 600 条普通行之后，下一条本该输出的普通行改为输出 `event=capped`（字段与被替换的那行相同，`why` 为空），每个 Job 只出这一次。之后的 `over`/`end` 不再输出。
3. **kill 行**：原 F8 条件成立的那一拍，**无论是否已经 capped**，都输出 `event=kill`，字段格式与 §1.3 相同。kill 行永远不会被替换成 `capped`，也不会触发 `capped`。
4. **Trail**：紧跟在 kill 行后面输出，与 kill 行一一对应，同样不受上限影响。
5. **次数**：原 F8 分支会置 `streamKilled`，所以每个 Job 最多 kill 一次。因此每个 Job 最多 1 条 kill 行、1 条 Trail，总行数 ≤ 600 + 1（capped）+ 1（kill）+ 1（Trail）= 603。
6. **顺序**（同一 tick 内）：`[SubDiag:streamF8] event=kill` → `[SubDiag:streamF8Trail]` → 既有的 `[SubDiag:stream] fallback … reason=kill`（`setReason`）→ 既有的 `[SubDiag:stream] kill`。后两行与 2a8bace 完全一样。
   capped 之后发生 kill 时，日志里 kill 行出现在 capped 行之后。分析端据此判断 kill 前的普通行被截断了（§5）。
7. **状态照常更新**：capped 只影响输出。环形缓冲、`f8OverStreak`、`f8InBand`/`f8BandStartMs` 在 capped 之后仍逐拍更新，所以 capped 之后的 kill 行字段（`bandMs`、`dUpto`、`cand`）和 Trail 内容仍然正确。
8. **行为不变**：这只改「是否输出」，不改原 F8 判定、kill 时机和状态迁移（§0 第 1 条）。

## 2. 宿主（C-2，`tools/asr_host/src/host_runtime.cpp` 的 `streamLoopLive`）

在每次 `channel->step(input, events)` 前后：

- step 之前记 `pos0 = channel->position16k()`、`utt0 = channel->utterance()`、`t0 = nowMs()`，再算出本步生效的提交点 `c`
  （finishing 时取 `min(committed16k, total16k)`，与 `StreamChannel::step` 相同）；
- step 之后记 `pos1`、`utt1`、`dt = nowMs() − t0`。

| 行（经 `diag()`，前缀 `[SubDiag:host]`，主进程原样透传、不节流） | 何时 | 字段 |
|---|---|---|
| `stream jump` | **跳读**：`c − pos0 > 48000`、`utt1 == utt0 + 1`、`pos1 == c − 8000`、`events` 为空（与 `StreamChannel` 的跳读规则一一对应；正常封口、splice、暂停恢复都不算） | `utt=<utt1> fromPos=<pos0> toPos=<pos1> committed=<c> skippedMs=<(pos1−pos0)/16>` |
| `stream slowStep` | `dt ≥ 1000` ms（单步同步解码长到流式保活断档） | `ms=<dt> fromPos=<pos0> toPos=<pos1> readMs=<(pos1−pos0)/16> utt=<utt1> events=<n>` |
| `stream summary` | **2026-12-17 修订（P2-2）**：流式线程运行期间每 5000 ms 一条周期累计行（`final=0`）；线程退出时再出一条最终行（`final=1`，正常结束、取消、fault 之前各一次）。见 §2.1 | `seq= final= elapsedMs= jumps= skippedMs= slowSteps= maxStepMs= decodeMsTotal= audioMs=`（逐字段定义见 §2.1） |
| `stream capped` | **2026-12-17 修订（P3-4）**：本次 open 的明细行第一次因上限被压掉时，立即输出一次。见 §2.2 | `jumps=<当时累计> slowSteps=<当时累计>` |

计数和累计量都放在 `streamLoopLive` 的局部变量里，不动 `HostRuntime` 的头文件。`stream summary` 让 T24 能算出**并发下的流式 RTF**（`decodeMsTotal / audioMs`）。
这是 G1 决议 §3 的第 1 项（含终稿总 RTF），定稿 RTF 取自 `[SubDiag:load] rtf`（流式启用时只算定稿）。

### 2.1 周期累计 `stream summary`（2026-12-17 修订，P2-2）

**为什么改**：原约定只在流式线程退出时输出 summary，有两种情况会丢：
- F8 kill、看门狗 kill 时，runner 在 `detachHost()` 里先断开信号、再杀进程，流式线程来不及退出；
- 正常结束时，定稿线程先发 `Done`，不等流式线程。runner 收到后立即 `detachHost()`，晚到的最终 summary 可能收不到。

丢掉的恰好是慢机样本，并发流式 RTF（G1 必报项 1）会因此缺样本、而且有偏。

**规则**：
1. **周期**：固定 5000 ms（单调时钟）。依据：
   - 与宿主定稿线程的 `summary windowMs=5000`、runner 的 `[SubDiag:load]`（每 5 s）同一节拍，C-3 可以对齐；
   - kill 时最多丢失约 5 s 的累计，相对 F8 的 10 s 门槛足够细；
   - 30 分钟的 open 约 360 行，开销可以接受。

   不提供测试钩子：冻结头不能动，用例按真实 5 s 运行（§4）。
2. **触发点**：每轮循环在 `channel->step()` 之后，用 step 之后那次 `nowMs()` 读数判断 `now − lastSummaryMs ≥ 5000`。满足就输出一行 `final=0`，并令 `lastSummaryMs = now`。`lastSummaryMs` 的初值是线程开始时的读数。
   - 不新增时钟读取，不新增线程或定时器，不在 `m_sh.mu` 锁内输出；
   - 每轮循环都会 step（至多等 20 ms 后醒来），所以不需要另设唤醒。
3. **最终行**：线程退出时（与原 summary 的时机和位置相同：正常结束、取消、fault 消息之前）输出 `final=1`。
   最终行**总是**输出，即使与上一条周期行相隔不到 5 s；它的 `seq` 是上一条加 1。
4. **字段**（均为整数，顺序固定，经 `diag()` 带 `[SubDiag:host] monoMs= job=` 前缀）：

   | 字段 | 含义 |
   |---|---|
   | `seq` | 本次 open 内从 1 起递增；周期行和最终行共用同一序列。新 open（新线程）重新从 1 开始 |
   | `final` | 周期行为 `0`，最终行为 `1`；每次 open 最多一条 `final=1` |
   | `elapsedMs` | 距本线程开始的毫秒数（就是触发判断用的那次读数减去起点） |
   | `jumps`、`skippedMs`、`slowSteps`、`maxStepMs` | 截至本行的**累计**值。含因上限没有输出明细的那些（§2.2） |
   | `decodeMsTotal` | 截至本行 Σ `event.decodeMs`。2026-12-17 起**用 double 累加，输出时四舍五入**（P3-6①），不再逐条截断 |
   | `audioMs` | 截至本行，流式 reader 成功读过的音频总量（16 k 样本数 / 16，整除） |

   例：`[SubDiag:host] monoMs=123456 job=1 stream summary seq=3 final=0 elapsedMs=15012 jumps=1 skippedMs=3500 slowSteps=0 maxStepMs=180 decodeMsTotal=4211 audioMs=11500`
5. **数据会丢多少**：宿主被杀或晚到的最终行丢失时，已经输出的周期行仍在主进程日志里。丢失的只是**最后一条周期行之后**的数据：
   - 最多约 5000 ms，再加上被杀时正在执行的那一步（单步可能长达数秒，那一步本来也没有完成，`decodeMs` 也不会计入）；
   - C-3 输出 `summaryFinal=false`，标明这次 open 的数是下界。

   **不**为了保住最终行去改 `Done` 的发送时序，也不加同步：那会改变定稿通道的行为，违反 §0 第 1 条。
6. **开销**：每次 open 至多 ⌈时长 / 5 s⌉ + 1 行。不计入 §2.2 的明细上限，也不会被 `capped` 压掉。

### 2.2 明细上限与 `stream capped`（2026-12-17 修订，P3-4）

- `jump`/`slowStep` 明细行每次 open 最多输出 **600** 条（原实现实际是 599 条）。
- 第 601 条明细应输出的那一刻，改为**立即**输出一次 `stream capped jumps=<累计> slowSteps=<累计>`；之后明细不再输出，但计数照常累加，并进入周期和最终 summary。
- 退出时不再补输出 `capped`。

## 3. 与既有字段的关系

| 既有 | 关系 |
|---|---|
| `ServiceDiagnostics::streamLagMaxSec` / AutoTest `streamLagMax` | 不变。新行提供逐秒轨迹和超线段时长，最大值仍以 A9 字段为准 |
| `streamKills` / `[SubDiag:stream] kill` | 不变。新的 `event=kill` 行出现在它之前，每次 kill 一一对应 |
| `streamFallbackReason`（`kill`） | 不变 |
| `[SubDiag:finish] level`（含 `reason=streamLag`） | 不变。L0↔L1 次数由 C-3 从这一行统计 |
| `[SubDiag:load]`（每 5 s） | 不变。`hostCpuCores`、`sysCpu`、`rtf` 由 C-3 从这一行取 |
| AutoTest `[SubDiag:stream]` 摘要 / JSONL | 不变。T24 分析脚本直接读应用日志；**不需要改 A9 结构体，也不需要改冻结头文件** |

可选的 M0 追加（**不在本单范围，默认不做**）：如果以后要让 AutoTest 摘要直接带计数（例如 `streamF8Over`、`streamF8Progress`、`streamJumps`），
需要在 `subtitle_diagnostics.h` 的 `RunnerProgressDiagnostics` / `ServiceDiagnostics` 里追加字段，这属于 M0 追加，要用户批准（规划 §4 的 B6）。

## 4. 测试要求（Codex 实现时一起提交；不得修改任何既有断言或阈值）

「既有断言」指 2a8bace 及以前就有的用例（含伪流式回归 187 项），一律不改。
T24 新加的用例（8598949/b22ef22/f45106a 引入的 `subtitle_d_service_stream_f8_*`、`host_stream_diag_*`、`autotest_t24_stream_observe`）只允许按本次修订改动对应的断言（第 5、9、14 条），其余照旧。

C-1（`tests/subtitle_service/service_tests.cpp`，沿用 fake 宿主回放）：

1. 不请求流式（模型设置为默认关闭）和旧宿主（无 `features`）两种情况：日志里没有 `[SubDiag:streamF8]`。
2. 复用 `stream_d5_stuck_restart` 的场景（新开一个用例，不改原用例）：只有一条 `event=kill`，出现在 `[SubDiag:stream] kill` 之前，字段为 `f8=1`、`cand=stalled`、`dUpto=0`。
   只有一条 Trail，最后一格 `lag > 10`。`launches == 2`、`streamKills == 1`，原断言照搬并且都通过（行为零变化）。
3. 慢而未死：脚本在 `committed` 远超水位时仍发出 `upto16k` 递增的 stream，使有值的 `lag > 10` 且 `dUpto > 0`。期望照常 kill（行为不变），并且 `cand=progress`。
4. 超线段：`3 < lag ≤ 10` 持续若干拍后回落，得到若干 `event=over` 和一条 `event=end`，`bandMs` 单调递增。
5. 行数上限：可以用测试钩子缩短时间，也可以直接构造长序列；断言到 600 行后只出一条 `capped`。
   **2026-12-17 修订（P2-1）**：capped 之后再让原 F8 条件成立，断言如下：
   - 仍有恰好 1 条 `event=kill`（`f8=1`），位于 `capped` 行之后；
   - 紧跟 1 条 Trail，两者都在 `[SubDiag:stream] kill` 之前；
   - capped 之后没有任何 `over`/`end`；
   - `launches`、`streamKills` 与原来相同。

   Trail 的每一格都有 `g`，最后一格的 `g` 等于 kill 行的 `gen`。

C-2（`tests/asr_host/test_host_stream.cpp`）：

6. fake `streamRtf=1.5`，开局 2 s 积压，按挂钟补齐喂音频（同 `host_stream_fake_rtf_sweep`）：至少一条 `stream jump`，
   它的 `toPos` 等于随后 stream 消息的 `begin16k`，且 `toPos − fromPos > 40000`。
7. fake `streamRtf=0.5` 锁步喂音频：没有 `stream jump`。
8. fake `streamRtf=3.0`，一次追加 1 s 音频：至少一条 `stream slowStep`，`ms ≥ 1000`。fake 的等待时间有下界，所以负载只会让它更慢，不会导致误判。
9. 流式线程退出时有一条 `stream summary`，其 `jumps` 等于第 6 条观察到的次数；不请求流式时没有任何 `stream jump/slowStep/summary` 行
   （`host_stream_load_without_stream_baseline` 原样通过）。
   **2026-12-17 修订**：「一条 summary」改为「恰好一条 `final=1`」，它的 `seq` 等于本 open 内 summary 的总条数；
   运行不足 5 s 的用例可能没有 `final=0` 行，不对此做断言。

2026-12-17 追加（P2-2、P3-4、P3-6①、P3-8，均为新用例或对 T24 新用例的更新）：

10. **周期 summary 多条**（宿主）：fake `streamRtf=0.5` 锁步喂音频，直到观察到至少 2 条 `final=0`（不设挂钟上限，用例 TIMEOUT 150），然后 finish。断言：
    - `seq` 从 1 起连续递增；
    - 各累计字段单调不减，`elapsedMs` 严格递增；
    - 恰好 1 条 `final=1`，而且是最后一条，`seq` 为前一条加 1；
    - 最终行的 `audioMs`、`decodeMsTotal` 与第 9 条的核对方法一致。
11. **被杀仍留有周期 summary**（宿主）：开流式喂音频，观察到至少 1 条 `final=0` 后，用 `host.proc.kill()` 强杀宿主。断言：
    - 杀之前收集到的 summary 全部是 `final=0`、`seq` 连续，没有 `final=1`；
    - 最后一条周期行的 `audioMs > 0`。
12. **明细上限**（宿主，P3-4）：如果在合理时长内构造不出 600 条明细，就把计数与输出判断写成 `.cpp` 内的小函数，用单元测试覆盖。
    断言第 601 条明细时立即出 1 条 `stream capped`、之后不再有明细，且最终 summary 的计数包含被压掉的部分。
    （也可以在报告里说明构造不出的原因，交 Claude 审查时决定。）
13. **runner 透传与 kill**（runner，可选）：fake 宿主回放发出 `[SubDiag:host] … stream summary seq=1 final=0 …`，之后走 F8 kill：
    - 应用日志里保留这条周期行，没有 `final=1`；
    - 原 kill 断言不变。
14. **C-3 解析**（`tests/autotest_ui/test_t24_stream_observe.py`）：用样例覆盖 §5.1 的全部规则——
    - 同一次 open 多条周期行加最终行，取最后一条；
    - 只有周期行没有最终行（被 kill），`summaryFinal=false`，RTF 照算；
    - 同一 Job 两次 open（`seq` 归 1），累计值相加；
    - 最后一条 summary 之后的明细计入；
    - capped 之后的 kill 仍计入 `f8Kills`、`cand`、`killStallSec`；
    - Trail 跨代时只取同代后缀；
    - 无 AutoTest 摘要时由 kill / fallback 行补值，`unclassifiedKills` 正确；
    - `naReason` 分类正确。
15. 不请求流式、旧宿主：仍然没有任何新行（第 1、9 条原样有效）。

新用例都要对负载稳健：断言只依赖确定性规则，不断言挂钟延迟上限（见 T22 报告 §11）。全部带 ci 标签，五套测试零新增失败，伪流式回归 187/187。

## 5. T24 日志分析（C-3，`tools/subtitle_eval/t24_stream_observe.py`，零依赖 Python）

输入：一个或多个应用日志（PC3 上 AutoTest 或手动录制产生）。输出：JSON（可选 CSV）。每个 Job 一条，另附汇总：

- G1 必报项：`streamN`、`streamLagMax`、`streamRevisions`、`streamFallbackReason`、`streamKills`（取自 `[SubDiag:stream]` 摘要）；
  按原因分的 L0↔L1 迁移次数与往返次数（`[SubDiag:finish] level`）；`hostCpuCores`、`sysCpu` 的均值和 P95；定稿 `rtf`（`[SubDiag:load]`）；
  并发流式 RTF（`stream summary`）；含终稿总 RTF ＝ 两者之和（并发实测口径）。
- F8：kill 次数，按 `cand` 分类计数，每次 kill 前水位停滞秒数（由 Trail 算出），超线段个数与时长分布，缺拍（`tickGapMs > 2000`）次数。
- 宿主：跳读次数、累计跳过秒数、slowStep 次数与最大单步毫秒数。
- 测试：样例日志放在 `tests/autotest_ui/samples/`，用 `unittest` 校验每个字段的提取结果；在 `tests/autotest_ui/CMakeLists.txt` 里
  仿照 `autotest_stream_to_cer` 登记为 ci 用例。

### 5.1 C-3 的同步改动（2026-12-17 修订）

**宿主 summary（P2-2）**
1. **划分 open**：同一 Job 内按日志顺序，遇到下面任一情况就开始一次新 open：
   - `seq` 回到 1，或 `seq` 小于等于上一条；
   - 宿主 `start` 事件；
   - 上一条是 `final=1`。

   旧格式的 summary（没有 `seq`）按「一行就是一次 open 的最终值」处理，兼容 93d86d8 产生的日志。
2. **取值**：每次 open 取 `seq` 最大的那一条（即最后一条）summary 的累计值，**不把同一 open 的多条相加**。
   这条的 `final=1` 时，该 open 记为完整；只有 `final=0` 时，记为**下界**（被杀或最终行没送达）。
3. **明细补计**：最后一条 summary 之后、同一 open 内出现的 `jump`/`slowStep` 明细，计入 `jumps`、`slowSteps`、`skippedMs`、`maxStepMs`。
   这些明细必定发生在最后一条 summary 之后，不会重复计数。没有任何 summary 的 open 仍按明细统计（现行逻辑）。
4. **流式 RTF**：每次 open 用所取那条 summary 的 `decodeMsTotal` 与 `audioMs`，按音频时长合并（与现行一致）。明细不参与 RTF。
5. **新增输出字段**（Job 级；汇总里给出合计）：

   | 字段 | 含义 |
   |---|---|
   | `summaryLines` | 本 Job 的 summary 行总数 |
   | `summaryOpens` | 至少有一条 summary 的 open 数 |
   | `summaryFinalOpens` | 有 `final=1` 的 open 数 |
   | `summaryFinal` | 所有有 summary 的 open 都有 `final=1` 时为 true，否则为 false；没有 summary 时为 null |
   | `streamRtfLowerBound` | 只要有一个 open 缺 `final=1`，就为 true |
   | `hostCapped` | 看到 `stream capped` 时为 true；现在它在发生时立即输出 |

**F8 行（P2-1、P3-8、P3-2）**
6. `event=kill` 在 `capped` 之后出现时照常计入 `f8Kills`、`cand`、`killStallSec`；同时 Job 级输出 `f8KillAfterCap=true`。
7. Trail 的格有 `g` 时，`stall_seconds` 只取与 kill 行 `gen` 相同的那段末尾后缀；没有 `g`（旧日志）时维持现行算法。
8. **`naReason`**（只做离线分类，不改 runner）：对 `cand=na` 的 kill，按下面顺序取第一个命中的：
   - `dUpto=-1` → `genChanged`；
   - `sinceAdvanceMs=-1` → `noAdvance`；
   - `dCommitted<=0` → `committedFlat`；
   - 其余 → `other`。

   汇总给出按 `naReason` 的计数。

**G1 回退字段（P3-7）**
9. 没有 AutoTest `[SubDiag:stream] streamN=` 摘要的 Job（手动录制）：
   - `streamKills` 取 `[SubDiag:stream] kill` 行的条数；
   - `streamFallbackReason` 取本 Job 第一条 `[SubDiag:stream] fallback … reason=` 的值；
   - 同时输出 `metricsSource="lines"`（有摘要时为 `"summary"`）。有摘要时摘要优先，行统计只用于核对。
10. 输出 `unclassifiedKills = streamKills − f8Kills`（任一项为 null 时为 null）。正常应为 0：
    - 大于 0 说明有 kill 没有对应的 `event=kill` 行（日志截断或旧版本）；
    - 小于 0 说明日志拼接有误。

## 6. 审查遗留 P3 的处理（2026-12-17）

出处：`T24-obs-review-report.md`（仓库外，Claude 审查 2a8bace..93d86d8）。纳入的条目已经写进上文，随本次补丁一起实现；不纳入的写明理由。

| # | 内容 | 处理 | 理由 |
|---|---|---|---|
| P3-1 | kill 那一拍 `dCommitted == 0` 时，真停滞也判 `na` | **不纳入**（判据不变） | `cand` 的条件就是候选判据的影子定义，改它属于 T25 的判据决策。C-3 用 `naReason=committedFlat` 单列这一类（§5.1 第 8 条），T24 报告再用 Trail 人工复核 |
| P3-2 | 本代从未推进过时 `sinceAdvanceMs=-1`，判 `na` | **纳入，只在 C-3 离线分类**（`naReason`） | 用 kill 行已有的字段就能离线区分，不需要改 runner 的输出格式 |
| P3-3 | fault 或禁用之后不出 `end` | **纳入，只改文档**（§1.3 `end` 行的注明） | 实现符合 §0 第 4 条，只是原约定没写清楚 |
| P3-4 | 宿主 `capped` 要等线程退出才输出；明细实际只有 599 条 | **纳入**（§2.2） | 与 P2-2 改的是同一段代码，改动小；不纳入的话，被 kill 时 capped 也会丢 |
| P3-5 | reader lambda 按引用捕获 try 块内的 `stats` | **不纳入**（不强制） | 目前没有悬垂调用。P2-2 要重写 summary 输出，Codex 可以顺手把计数器的生命期移到 `channel` 之前，但**不得**改变最终 summary 在 fault 消息之前输出的顺序 |
| P3-6 | ① `decodeMs` 逐条截断；② L1→L0 恢复时跳过的音频没有记录 | **① 纳入**（§2.1 第 4 条，double 累加）；**② 不纳入** | ① 是同一行代码，顺手修。② 需要新增行类型，T24 不依赖它，L0↔L1 次数已经能从 `[SubDiag:finish] level` 得到 |
| P3-7 | 手动录制的日志里 kill 数、回退原因为 null；没有 `unclassifiedKills` | **纳入**（§5.1 第 9–10 条） | 只改 C-3。T24 可能用到手动录制的日志，不纳入的话 G1 字段会缺失 |
| P3-8 | Trail 跨代；`sysCpu`/`hostCpuCores` 的 0 可能代表「未测」 | **前半纳入**（Trail 加 `g`，§1.3；C-3 只取同代后缀，§5.1 第 7 条）；**后半不纳入** | Trail 跨代会让停滞秒数偏大，直接影响 T24 结论。CPU 的 0 值属于既有 `[SubDiag:load]` 的语义，C-3 在输出说明里注明即可，不改口径 |
| P3-9 | §0「只多读一次单调时钟」的笔误 | **已修正**（§0 第 5 条） | 文档笔误 |
| P3-10 | 误提交的 pyc 留在历史里；`.gitignore` 没有忽略 | **纳入，可选**：补丁里可以在 `.gitignore` 加 `__pycache__/`、`*.pyc` | 不改写历史，保证能快进 |

## 7. 修订记录

| 日期 | 修订 | 依据 |
|---|---|---|
| 2026-12-16 | 初版（`2c18095`）；记录 U2 决定、对齐批准编号（`2a8bace`） | 用户「批准，让Claude进行下一步任务的规划和执行」；「8个点全部同意」 |
| 2026-12-17 | ① P2-1：kill 行和 Trail 不计入、也不受 runner 600 行上限影响（§0 第 5 条、§1.1、§1.3、§1.5）<br>② P2-2：宿主 `stream summary` 改为每 5 s 的周期累计行加最终行，带 `seq`/`final`/`elapsedMs`（§2、§2.1）<br>③ P3-4：宿主明细上限改为 600 条，`stream capped` 改为立即输出（§2.2）<br>④ 纳入 P3-2、P3-3、P3-6①、P3-7、P3-8 前半、P3-10（§6）<br>⑤ 修正 §0 第 5 条的笔误「每步只多读一次单调时钟」，统一为 §2 的两次<br>⑥ 测试要求追加第 10–15 条，修订第 5、9 条（§4）；C-3 的同步改动（§5.1） | 用户原话（经管家转达）：「先让Claude修订观测约定，Codex补两处记录缺口，修完我再批推送」。审查依据 `T24-obs-review-report.md`（P1 0、P2 3、P3 10）。F8 判据、降级规则与数值（O15 §5.4、d-3）不变 |
