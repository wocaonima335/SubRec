# T24 F8 观测埋点：接口约定（只记录，不改判据）

状态：T23 前接口约定（Claude 终端，2026-12-16），交 Codex 终端实现（模块 C-1 / C-2 / C-3），Claude 审查。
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
   宿主每步只多读一次单调时钟。每个 Job 新增的 runner 行数上限 600，宿主每次 open 的流式诊断行上限 600；超过后只再输出一行 `capped`。

## 1. 主进程 runner（C-1，`subtitle/service/subtitle_job_runner.cpp`）

### 1.1 新增状态（`.cpp` 内）

| 名称 | 位置 | 语义 |
|---|---|---|
| `streamUptoAdvanceMs` | `RunnerState` | 最近一次**因 stream 消息**使 `streamUpto` 变大的 `clock.nowMs()`。只在 `streamReady` 回调里更新；`resetStreamOrigin()` 的起点修正**不算**推进。`launch()` 与新 Job 激活时清零 |
| `f8Ring` | `Job` | `std::array<F8Sample,16>` + 写指针。每个非 finishing 的 tick 写一格（无论 `streamLagSec` 有没有值） |
| `F8Sample` | `.cpp` 结构体 | `nowMs`、`gen`（hostGen）、`valid`、`why`（无值原因，见 1.2）、`lagSec`、`upto`（streamUpto）、`committed`、`verdictOk`（`watchdogChecked && verdict == Ok`）、`level` |
| `f8OverStreak` | `Job` | 同一 `gen` 内连续「有值、> 10 s、`verdictOk`」的 tick 数；不满足或换代就清零 |
| `f8InBand` / `f8BandStartMs` | `Job` | 当前是否处在 `streamLagSec > 3` 的超线段，以及该段的起点 |
| `f8Lines` | `Job` | 本 Job 已输出的 `[SubDiag:streamF8]` 行数（上限 600） |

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
| 超线段结束：首次回到 `≤ 3 s`、变成无值或换代 | `end` |
| 达到 600 行上限 | `capped`（只输出一次） |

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
`job=<id> gen=<g> samples=[{"dt":-15012,"v":1,"why":"","lag":4.10,"u":160000,"c":225600,"ok":1,"lv":0},…]`。
`dt` 是相对 kill 时刻的毫秒数。离线分析靠它还原 kill 前 15 s 的水位推进史。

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

## 2. 宿主（C-2，`tools/asr_host/src/host_runtime.cpp` 的 `streamLoopLive`）

在每次 `channel->step(input, events)` 前后：

- step 之前记 `pos0 = channel->position16k()`、`utt0 = channel->utterance()`、`t0 = nowMs()`，再算出本步生效的提交点 `c`
  （finishing 时取 `min(committed16k, total16k)`，与 `StreamChannel::step` 相同）；
- step 之后记 `pos1`、`utt1`、`dt = nowMs() − t0`。

| 行（经 `diag()`，前缀 `[SubDiag:host]`，主进程原样透传、不节流） | 何时 | 字段 |
|---|---|---|
| `stream jump` | **跳读**：`c − pos0 > 48000`、`utt1 == utt0 + 1`、`pos1 == c − 8000`、`events` 为空（与 `StreamChannel` 的跳读规则一一对应；正常封口、splice、暂停恢复都不算） | `utt=<utt1> fromPos=<pos0> toPos=<pos1> committed=<c> skippedMs=<(pos1−pos0)/16>` |
| `stream slowStep` | `dt ≥ 1000` ms（单步同步解码长到流式保活断档） | `ms=<dt> fromPos=<pos0> toPos=<pos1> readMs=<(pos1−pos0)/16> utt=<utt1> events=<n>` |
| `stream summary` | 流式线程退出时（正常结束、取消、fault 之前各一次） | `jumps= skippedMs= slowSteps= maxStepMs= decodeMsTotal=<Σ event.decodeMs> audioMs=<流式读过的音频总毫秒>` |

计数和累计量都放在 `streamLoopLive` 的局部变量里，不动 `HostRuntime` 的头文件。`stream summary` 让 T24 能算出**并发下的流式 RTF**（`decodeMsTotal / audioMs`）。
这是 G1 决议 §3 的第 1 项（含终稿总 RTF），定稿 RTF 取自 `[SubDiag:load] rtf`（流式启用时只算定稿）。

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

C-1（`tests/subtitle_service/service_tests.cpp`，沿用 fake 宿主回放）：

1. 不请求流式（模型设置为默认关闭）和旧宿主（无 `features`）两种情况：日志里没有 `[SubDiag:streamF8]`。
2. 复用 `stream_d5_stuck_restart` 的场景（新开一个用例，不改原用例）：只有一条 `event=kill`，出现在 `[SubDiag:stream] kill` 之前，字段为 `f8=1`、`cand=stalled`、`dUpto=0`。
   只有一条 Trail，最后一格 `lag > 10`。`launches == 2`、`streamKills == 1`，原断言照搬并且都通过（行为零变化）。
3. 慢而未死：脚本在 `committed` 远超水位时仍发出 `upto16k` 递增的 stream，使有值的 `lag > 10` 且 `dUpto > 0`。期望照常 kill（行为不变），并且 `cand=progress`。
4. 超线段：`3 < lag ≤ 10` 持续若干拍后回落，得到若干 `event=over` 和一条 `event=end`，`bandMs` 单调递增。
5. 行数上限：可以用测试钩子缩短时间，也可以直接构造长序列；断言到 600 行后只出一条 `capped`。

C-2（`tests/asr_host/test_host_stream.cpp`）：

6. fake `streamRtf=1.5`，开局 2 s 积压，按挂钟补齐喂音频（同 `host_stream_fake_rtf_sweep`）：至少一条 `stream jump`，
   它的 `toPos` 等于随后 stream 消息的 `begin16k`，且 `toPos − fromPos > 40000`。
7. fake `streamRtf=0.5` 锁步喂音频：没有 `stream jump`。
8. fake `streamRtf=3.0`，一次追加 1 s 音频：至少一条 `stream slowStep`，`ms ≥ 1000`。fake 的等待时间有下界，所以负载只会让它更慢，不会导致误判。
9. 流式线程退出时有一条 `stream summary`，其 `jumps` 等于第 6 条观察到的次数；不请求流式时没有任何 `stream jump/slowStep/summary` 行
   （`host_stream_load_without_stream_baseline` 原样通过）。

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
