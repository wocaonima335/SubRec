# SubRec OBS 对齐版 P6 · 第五轮终审报告（N4-1 / N4-2 最小修复，只读）

- 终审范围：`ba6621f5d97982299ee980e8fce2132531e6eaf3..c33457db802895b91c4e181499accc4f8eb0b8f1`（1 个 commit `c33457d`，2 个文件，+253/−61）
- 输入：上轮报告 `SubRec-obs-p6-rereview3.md`（N4-1/N4-2 定义与修复建议）；`review_obs_p6_rereview4/{commits.txt,name_status.txt,p6_fix4.diff,files/}`；设计 §6.2–§6.3
- 行号以 `review_obs_p6_rereview4/files/`（= c33457d）为准；`eval` = `tools/subtitle_eval/obs_gap_eval.py`，`test` = `tools/subtitle_eval/test_obs_gap_eval.py`；`prev` = ba6621f 版评估器
- 方式：只读。单测、探针均在 `/workspace/claude-run/work/p6_rereview4_selftest/` 独立副本运行；仓库仅 `git rev-parse/branch/status/log/diff/show`；未 checkout/commit，未碰 PC3 与 `SubRec_t22`，未用子代理。

## 0. 总体结论：**Pass**

- **N4-1 闭环**：`_estimate_reference_offset` 改为“前缀（首暂停前）≥ 3 个样本时只用前缀”，否则按时间顺序取第一个 ≥ 3 的暂停间段，最后才合并“前缀 + 第 1 段”；details 输出 `offsetSource` / `offsetSourceNote`。复现上轮探针：每次暂停累积 5 ms（真值 50 ms）→ 报 **50 ms / fail / ITimelineMapper=yes**（prev 为 25 ms / pass）。4/8 ms 同样恢复为 40/80 ms fail。
- **N4-2 闭环**：映射不全只把该轮 `cueTiming` 置为 insufficient，`run_status` 按 {timing, crossing, latency} 合成；`mapping_incomplete` 的 `any()` 覆盖已删除。同轮 / 跨轮真实触发（跨暂停、暂停后 final 延迟、其他轮 cueTiming fail）都能得到 `yes`；无真实 fail 时一律 `insufficient_data`，**没有误报 yes**（11/11 探针符合预期，prev 有 5 例不符）。
- **Codex 标注的回退细节**：边界安全（前缀用 `<`、段用 `>=`，不重不漏；0/1 次暂停和前缀为空都有正确处理）。“各段都 < 3 → 合并前缀 + 第 1 段”经探针验证只吸收约 δ/2，是合理的补充。残余风险只在“前缀 < 3 且回退到第 k 段”时出现：累积型误差会被吸收 kδ，存在窄幅漏报窗口。驱动下首暂停约在第 109 s，前缀正常有约 20 条语音，触发条件很苛刻，**定为 P3（可接受）**，见 §3。
- 改动边界合规：仅 2 个 Python 文件，C++ / 冻结头 / `.ps1` / CMake 0 改动；**40/40 单测全绿**。

| 类别 | 数量 | 编号 | 说明 |
|---|---|---|---|
| 残余 P1 | 0 | — | — |
| 残余 P2 | **0** | — | N4-1、N4-2 均已闭环（§2） |
| 新引入 P1 | 0 | — | — |
| 新引入 P2 | **0** | — | 回退细节评估见 §3 |
| P3 建议 | 5 | Q6-1 … Q6-5 | 见 §6。Q6-1/Q6-2 与回退相关；Q6-3 是前缀估计的抖动余量（N4-1 的取舍）；Q6-4/Q6-5 是既有问题的新观察 |

---
## 1. 改动边界核验

| 检查 | 命令（`SubRec_t24obs` 只读） | 结果 |
|---|---|---|
| commit / 文件 | `git log --oneline ba6621f..c33457d`；`git diff --name-status` | 1 个 commit；仅 eval、test 两个 `M`，与 `name_status.txt` 一致 |
| C++ / 头 / CMake | `git diff --name-only … -- '*.cpp' '*.h' '*.hpp' '*.c' '*.cc' 'CMakeLists.txt' '**/CMakeLists.txt' '*.cmake' \| wc -l` | **0**（含冻结头） |
| PowerShell / 删除 | `-- '*.ps1'`；`--diff-filter=D` | **0** / **0** |
| 快照一致性 | `git show c33457d:<f> \| cmp - files/<f>`；`git diff ba6621f c33457d \| cmp - p6_fix4.diff` | 全部逐字节一致 |
| HEAD / 分支 | `git rev-parse HEAD`；`git branch --show-current` | `c33457d…` / `ai-subtitle-obs` |

---
## 2. N4-1 / N4-2 逐点核验

| 要求（rereview3 §3/§7） | 实现（c33457d） | 验证 | 结论 |
|---|---|---|---|
| N4-1 ① 前缀锚点 ≥ 3 时只用前缀 | eval:1243 前缀 = `begin_ms < first_pause_ms`；eval:1331-1333 先 `try_candidate(prefix,"prefix")`，≥ 3 即返回；全量输出候选已删除（diff:9-15） | §4 P-A：δ = 3/4/5/8 ms → 30/40/50/80 ms，与真值完全一致，`source=prefix`，samples=22；加噪 ±15 ms 时 δ = 4/5 → 40/49 fail / yes | **闭环** |
| N4-1 ② 前缀不足时取首个 ≥ 3 的暂停间段 | eval:1335-1349 由 `pause_intervals` 还原各暂停的媒体起点 `pause_media_starts`，段 k = [起点 k, 起点 k+1)，按顺序取第一个 ≥ 3 的段；eval:1351-1361 各段都 < 3 时再合并“前缀 + 第 1 段” | −120 s（前缀无语音）：δ=0 → 0 pass；δ=5 → `segment-1`，40 ms fail / yes（理论 (N−1)δ=45，含 ±jitter 后加噪为 69 ms fail） | **闭环**（回退评估见 §3） |
| N4-1 ③ 输出 `offsetSource` 和回退附注 | eval:1320-1328：`offsetSource` = `prefix`/`segment-k`；回退时写 `offsetSourceNote` “offset may include pause-related errors from the first k pauses”；失败时 eval:1363-1366 写 `offsetSamples` | CLI details 可见；失败路径 `offsetSamples`=各候选最大值，`estimatedOffsetMs=None` | **闭环** |
| N4-1 ④ 补测试：每次暂停累积 +5 ms → fail | test:835：10 次暂停，前缀 4 条，暂停后累积 5 ms；断言 `offsetSource=prefix`、偏移 0±1、maxErr 50±1、cueTiming/M9=fail、ITimelineMapper=yes | 新测试跑 prev：`KeyError offsetSource`；去掉该断言后仍失败于 `estimatedOffsetMs = −20.0 ≠ 0`（prev 吸收了误差），说明测试确实能区分 | **闭环** |
| N4-2 ① `mapping_reason` 只影响 cueTiming | eval:1958-1966 `timing_status` 在 `mapping_reason` 非空时为 insufficient；eval:1969-1975 `run_status` 恒按三项合成（有 fail 即 fail）；删除了 `if mapping_reason: run_status = insufficient`（diff:151-160） | §4 P-B N2/N3/N4：同一轮“跨暂停 ×3 / final 延迟 1500 ms / 缺墙钟 + 跨暂停”→ run=fail，timing=insufficient | **闭环** |
| N4-2 ② 删除激活层 `any()` 覆盖 | eval:2222-2228 恢复为 `yes if _bool_trigger(m9) else insufficient if M9 insufficient else no`（diff:175-189） | P-B N1/N5：其他轮真实 fail + 本轮映射不全 → **yes**；N6–N11：无真实 fail → 全部 `insufficient_data`，**无误报 yes** | **闭环** |
| N4-2 ③ 补测试：跨轮 / 同轮 | test:900 两个 subTest（`cross-round`、`same-round`）断言 M9=fail、ITimelineMapper=yes，且 timing=insufficient、reason 保留 | 新测试跑 prev：两个 subTest 都 FAIL | **闭环** |

**R3-1 是否回归**：映射不全时 `timing_status` 仍强制为 insufficient（eval:1960），`_reference_cues_for_run` 在证据计数 > 区间数或无法估计时仍返回 `[]`（eval:1386-1405）。P-B N8（缺墙钟 + 20 ms/次残差）、N9（无法估计）仍为 insufficient，不会退回到 rereview2 D'/D'' 那种由错误映射导致的 yes。旧 38 项测试在新评估器上 38/38 OK。

---
## 3. Codex 标注的回退细节评估（前缀 / 各暂停间段均 < 3）

**实现顺序**（eval:1331-1367）：前缀 ≥ 3 → `segment-1 … segment-N` 中第一个 ≥ 3 的段 → 仅当前缀非空且所有段都 < 3 时，合并“前缀 + 第 1 段”（source 仍记为 `segment-1`）→ 都不满足则返回 `None`（insufficient）。

**边界安全性：通过。**
- 区间划分：前缀用 `< first_pause`，段用 `[起点 k, 起点 k+1)`，末段到 `inf`，不重不漏。与 `_continuous_output_ms`（eval:1210-1217，`>=` 起点算作暂停后）的口径一致。
- 排序：`_pause_mapping_intervals` 已排序（eval:1152）。暂停起点相同时中间段为空，直接跳过。
- 0 次暂停（T2/T3 经 M5 走这条路）：只尝试前缀（即全量），没有段，也不合并，行为与 prev 完全相同。1 次暂停：`segment-1` 到 `inf`。前缀为空时不合并 → None。
- 每个候选都要求 ≥ 3 个样本。在 ±15 ms 抖动下，3 个样本的中位数所造成的最大误差 ≤ 30，不会超过“> 30”的门槛，所以回退本身**不会引入误激活**。
- 小瑕疵：eval:1365-1366 是死代码（≥ 3 时 `try_candidate` 已经返回）；合并候选与纯 `segment-1` 同名，见 Q6-2。

**漏报分析**（累积型误差，每次暂停 +δ，共 N=10 次；以 `segment-k` 为偏移源时测得的最大误差为 max(k, N−k)·δ）：

| 探针（§4 P-C，参考同步稀疏，避免 Q6-4 干扰） | 选用来源 | 真值 | 测得 | 判定 |
|---|---|---|---|---|
| F2s 前缀 2 / 各段 2，δ = 0 / 3.5 / 5 | 合并“前缀 + 第 1 段”（4 样本） | 0 / 35 / 50 | 0 / 34 / 47 | pass / **fail** / **fail** ✓ |
| F3s 前缀 2 / 第 1 段 1 / 其余各 2，δ = 5 | 合并（3 样本） | 50 | 50 | fail ✓ |
| F1s 前缀 2 / 第 1 段 2 / 第 2 段密集，δ = 3.5 / 5 | `segment-2` | 35 / 50 | **28** / 40 | **pass（漏报）** / fail |
| F4 前缀 0 / 第 1–4 段各 2 / 其余密集，δ = 5 | `segment-5` | 50 | **25** | **pass（漏报）** |
| F5 前缀 0 / 各段 2；F6 每段 1 | — | — | None | insufficient（保守）✓ |
| F7 非累积：仅第 2 段 +50 ms，前缀 / 第 1 段各 2 | `segment-2` | 50 | 50 | fail ✓（被吸收的误差会在其他段以反号出现） |
| −120 s（前缀无语音），δ = 5，无噪 / 加噪 | `segment-1` | 50 | 40 / 69 | fail ✓ |

**结论：合理，定为 P3（可接受）。**
1. **合并回退本身是正向补充**：它只吸收约 δ/2，否则这种情况只能给 insufficient。
2. **漏报只出现在“前缀 < 3 且偏移源为 `segment-k`”时**，窗口为真值 ∈ (30, 30·N/max(k, N−k)]：k=1 时 (30, 33.3]，k=2 时 (30, 37.5]，k=5 时 (30, 60]。非累积误差不受影响。
3. **真实场景下触发条件很苛刻**：AutoTest 首暂停在 `recordMs/(cycles+1)` ≈ 109 s（autotest_subtitle.h:169-176）。驱动正常放音时前缀约有 20 条 cue（P-A 中 exact 22 条，加噪 6 条）。要走到 k ≥ 2，需要开头约 3.5 min 内几乎没有可匹配语音，属于异常采集；此时 `offsetSourceNote` 已经提示了风险。
4. **可改进的地方**：F1s 中先试 `segment-2`，再试合并候选；如果把合并提前（或改为“前缀 + 第 1..k 段累积，直到 ≥ 3”），吸收的误差 ≤ δ/2。scratch 猴补验证（`probe_reorder.py`）：F1s δ = 3.5 / 5 → 34 / 47 fail。见 Q6-1。

---
## 4. 探针验证（`p6_rereview4_selftest/probe_*.py`，输出在同目录 `*.out`；`VERSION=new|prev`）

构造沿用 rereview3 的 `probe_common`：T7 录 20 min，10 次暂停（1–30 s，墙钟字段齐全）；参考 60 min，句子两两不相似；加噪模式下 70 % 句子含 ASR 错字，起点抖动 ±15 ms。

| 探针 | 构造 | c33457d 实测 | prev（ba6621f） | 结论 |
|---|---|---|---|---|
| **P-A N4-1**（`probe_n41.py`） | seed7 +5 s，无噪，每次暂停累积 3 / 4 / **5** / 8 ms | 30 pass / 40 / **50** / 80 fail；`source=prefix`，samples=22；ITimelineMapper=**yes** | 20 / 25 pass（rereview3） | **闭环** |
| P-A 加噪 | 同上，±15 ms，δ = 4 / 5 | 40 / 49 fail / yes，samples=6 | — | ✓ |
| P-A 回退 | −120 s（前缀无语音），δ = 0 / 5 / 5（加噪） | 0 pass / 40 fail / 69 fail；`source=segment-1` | — | ✓（见 §3） |
| **P-B N4-2**（`probe_n42.py`，小型夹具） | N1 跨轮跨暂停；N2 同轮跨暂停；N3 同轮 final 延迟 1500 ms；N4 缺墙钟 + 跨暂停；N5 run01 timing 36 ms + run02 缺墙钟 | **5 例全部 M9=fail、yes**；映射不全的那一轮 timing=insufficient，reason 保留 | 5 例 ITimelineMapper 都是 insufficient（N1 的 M9=fail；N5 还因 N4-1 只测得 24 ms） | **闭环** |
| P-B 不误报 | N6/N7 一轮通过 + 一轮无法估计 / 缺墙钟；N8 缺墙钟 + 20 ms/次残差；N9 无法估计；N10 缺墙钟 + 显式 `cueStartErrorsMs=[100]`；N11 对照 | **6 例全部 insufficient_data，无 yes** | 相同 | ✓ |
| P-B 真实规模（`probe_mask.py`） | C：run01 跨暂停 ×3 + run02 未放音频；D：同轮跨暂停 + 未放音频；E：run01 通过 + run02 未放音频 | C/D **yes**；E insufficient | C/D insufficient（rereview3） | **闭环** |
| **P-C 回退**（`probe_fallback.py`） | 见 §3 表格（F1–F7，`a/b/c/d` 四组） | 合并回退 ✓；`segment-k` 存在窄幅漏报 | — | P3（Q6-1） |
| P-C 重排验证（`probe_reorder.py`） | 猴补：先试“前缀 + 第 1 段” | F1s δ = 3.5 / 5 → 34 / 47 fail | — | Q6-1 可行 |
| **P-D R3-1 回归**（`probe_offset.py`） | 0 / +5 s / −30 s / +100 s / ±120 s / ±300 s / +900 s / +23 min，加噪；±120 s 无噪 | **13/13 pass**，估计误差 ≤ 14 ms；无噪时 maxErr 0 | rereview3 也全部 pass | 无回归，但余量变小（Q6-3） |
| P-D 证据不全（`probe_evidence.py`） | 10 段全缺墙钟 / 仅第 4 段缺 / 无 `pauseIntervalsMs` / 无计划键；未放音频；只有 2 条匹配 | 6 例全部 insufficient，ITimelineMapper=insufficient；未放音频单轮耗时 99.2 s（rereview3 为 91.8 s） | 相同 | R3-1 无回归 |
| P-D 抖动余量（`probe_jitter.py`、`probe_twopass.py`） | seed5 +5 s / −30 s / −120 s：前缀 exact 锚点只有 3 个 | maxErr **29**（门槛 > 30），prev 为 18；只放宽 fuzzy 阈值无效（仍 3 样本）；两遍法猴补后 samples 15–21，maxErr 20 / 23 | — | Q6-3 |
| P-E 映射伪影（`probe_debug_f2r.py`） | 稀疏输出 + 参考中存在无对应输出的 cue | 22 条输出只匹配上 9 条，maxErr 18（真值 50）；DP 选用 (3,1) 合并（ratio 0.75–0.8），随后被 0.2 门槛拒绝 | `_align_cues` 未改动 | 既有问题（Q6-4） |

---
## 5. 离线自测（40 项）

```
$ S=/workspace/claude-run/work/p6_rereview4_selftest
$ cp -r review_obs_p6_rereview4/files/tools/subtitle_eval $S/ && cd $S/subtitle_eval
$ python3 --version                              → Python 3.13.5
$ grep -c '    def test_' test_obs_gap_eval.py    → 40
$ python3 -m unittest -v test_obs_gap_eval
... 40 个用例全部 ok（完整输出见 $S/unittest.out）...
Ran 40 tests in 2.524s
OK
```

**结论：40/40 全绿。**新增 2 项：
- test:835 `test_t7_pause_residuals_are_not_absorbed_into_reference_offset`
- test:900 `test_m9_mapping_incomplete_does_not_mask_pause_crossing_fail`（含 `cross-round`、`same-round` 两个 subTest）

**交叉运行：**
- 新测试 + prev 评估器：`Ran 40, FAILED (failures=2, errors=1)`，失败的正好是上面 2 项新测试（3 处）。说明这两项测试确实是回归测试。
- prev 测试 + 新评估器：`Ran 38, OK`。说明旧测试的断言没有被放宽。
- 输出文件：`$S/cross_newtests_preveval.out`、`$S/cross_prevtests_neweval.out`。

**覆盖缺口：**回退路径（`segment-k`、合并“前缀 + 第 1 段”、`offsetSourceNote`）没有专门的测试，见 Q6-2。

---
## 6. P3 建议（不影响 Pass/Fail）

| 编号 | 位置 | 问题 | 建议 |
|---|---|---|---|
| Q6-1 | eval:1340-1361 | **回退顺序。** 先试 `segment-2…N`，最后才试合并候选，导致 F1s（前缀 2、第 1 段 2、第 2 段密集）选用 `segment-2`，吸收 2δ：真值 35 → 测得 28，pass。漏报窗口见 §3 | 前缀不足时按“前缀 + 第 1..k 段”累积，直到 ≥ 3 样本，而不是单独取第 k 段；猴补验证 F1s → 34 / 47 fail |
| Q6-2 | eval:1359、1363-1366；test | 合并候选的 source 仍记为 `segment-1`，无法与纯第 1 段区分；eval:1365-1366 不可达；回退路径（`segment-k`、合并、`offsetSourceNote`）没有测试 | source 改为 `prefix+segment-1`；删除死分支；补 2 条测试（−120 s 走 `segment-1`；前缀 2 + 各段 2 走合并） |
| Q6-3 | eval:1301-1307、1331 | **前缀估计的抖动余量变小（N4-1 的取舍）。** 前缀只用 exact 锚点：70 % 句子带错字时只剩 3–6 个，中位数本身偏差最多约 15 ms，seed5 maxErr 达到 **29**（prev 为 18，门槛 > 30）。±15 ms 抖动下数学上限是 30，不会误判；但如果真实抖动 > 15 ms，就可能误报 fail / yes。放宽 fuzzy 触发阈值（`< 10`）无效，原因是 Q6-4 | 两遍法：先用 exact 前缀得到 o₁，再只把前缀窗口内的参考与前缀输出做 `_align_cues`，用全部匹配重新取中位数。猴补验证 samples 3 → 15–21，maxErr 29 → 20 / 23 |
| Q6-4 | eval:1797-1825（未改动） | **既有问题：`_align_cues` 的代价结构。** 跳过一条的代价 0.9 高于 (3,1) 合并（ratio ≈ 0.78 + 0.04）。参考中存在无对应输出的 cue 时（遗漏、录制末尾、全量参考对短候选），DP 会选择合并，随后被 0.2 门槛整体拒绝，丢掉本来精确的匹配。P-E：22 条只匹配上 9 条，maxErr 18（真值 50）；同时导致 fuzzy 回退失效。密集场景影响小（P-A 匹配 194/≈200） | 合并的 ratio > threshold 时视为不可选（或代价 ≥ 2×skip）；配合 Q5-3 的时间窗约束 |
| Q6-5 | eval:1301-1307、1993 | **性能与提示文字。** 估计失败时，前缀 + 10 段 + 合并各跑一次 fuzzy DP：未放音频单轮 99 s（rereview3 为 92 s），两轮 133 s（125 s）。同轮存在真实 fail 时，case.reason 仍为 “cannot estimate reference offset”（N2），容易让人误以为整轮无效 | DP 只在候选附近的参考窗口内做（Q5-1）；reason 改为 “cueTiming: …” 前缀 |

上轮的 Q5-1 … Q5-6（重复短句锚点、常量偏差、证据计数、极端缺漏）本轮不在修复范围，状态不变。其中 Q5-5（显式 `cueStartErrorsMs` 被映射不全覆盖）在 P-B N10 中仍可复现。

---
## 7. 结论与后续

- **签字：Pass。**N4-1、N4-2 均彻底闭环；R3-1 无回归；没有残余或新引入的 P1/P2；40/40 单测全绿；改动边界合规。现有 PC3 证据可以直接用 c33457d 重跑评估，无需重新采集。
- **建议**在 PC3 首轮试跑后合并处理：Q6-3（两遍法，提升误激活余量）> Q6-4（DP 代价）> Q6-1/Q6-2 > Q6-5，以及上轮遗留的 Q5-x。
- 试跑报告中如果出现 `offsetSource ≠ prefix`，并且 maxErr 落在 [30·max(k, N−k)/N, 30] 区间内，建议人工复核。

---
## 附：环境与操作记录

- **只读材料：**`review_obs_p6_rereview4/` 全部文件；`SubRec_t24obs` 只执行了 `git rev-parse/branch/status/log/diff/show`，包括对 `tools/run_obs_shortfall_matrix.ps1` 和 `capture/autotest_subtitle.h`（c33457d）的只读查看。没有 checkout、commit、push；没有触碰 `SubRec_t22`。
- **写入的文件只有两处：**
  - 本报告；
  - `/workspace/claude-run/work/p6_rereview4_selftest/`，包括：
    - 代码副本：`subtitle_eval/`（快照副本）、`prev_ba6621f/`（`git show` 导出）、`cross_*`、`fixcheck_q63/`；
    - 探针：`probe_common.py`（取自 rereview3）、`probe_n41.py`、`probe_n42.py`、`probe_fallback.py`、`probe_reorder.py`、`probe_jitter.py`、`probe_twopass.py`、`probe_debug_f2r.py`、`probe_mask.py`、`probe_offset.py`、`probe_evidence.py`；
    - 输出：各探针的 `*.out`、`unittest.out`。
- **复现命令：**`cd p6_rereview4_selftest && VERSION=new|prev python3 probe_<name>.py [组名]`；单测为 `cd subtitle_eval && python3 -m unittest -v test_obs_gap_eval`。
- 没有连接 PC3，没有执行 PowerShell，没有使用子代理，没有读取或输出任何密钥或 token。
