# SubRec OBS 新 UI 冒烟修复复审（b058087e..88454111，前提交 84c38889 + 返工 88454111）

**结论：Fail — P1: 1, P2: 2, P3: 4**

| 级别 | 数量 | 一句话 |
|---|---|---|
| P1 | 1 | N-P1-1：`tests/ui/taskbar_overlay_tests.cpp:154-157` 断言“SurfaceAboutToBeDestroyed 时 `handle()` 为空”与 Qt 销毁顺序相反，Windows 上必然失败，新增 CI 步骤 `windows-build.yml:336-346` 会让 build job 变红并阻断打包/发布 |
| P2 | 2 | R-P2-1：P1-1 要求的受控音源、录制时长下限和 PC3 ≥3 次复测都没落地，原冒烟复跑仍是 `currentLine= false`；R-P2-2：新 Windows 回归不经过原生过滤器，换回基线代码同样全绿，退出期崩溃路径仍没有“先红后绿”的锁定 |
| P3 | 4 | N-P3-1 late-final 用例断言偏弱；N-P3-2 `noFinalDuringLive` 区分不了信号断链；N-P3-3 Live 可见性用例余量依赖首个 lineTimer tick；N-P3-4 OFF 等价检查器被整体放宽且未披露 |

上轮 10 项：P2-1、P3-1～P3-6 已关闭；P1-1、P2-2、P2-3 部分关闭（P2-2 只剩 P3 级残留）。512 容差已完整回退，根因已更正，D5=B 未动，冻结头/QML 0 改动，legacy 除 shutdown（P3-5 要求的有意变化）外逐路径等价，新诊断日志与 `obs_gap_eval.py` 完全兼容。详见文末“汇总核对”。

- 审查对象：`b058087e496e6e56e8a4d7e15c953d476dd227cf..8845411115e418aa3e0246199e364222c925fd42`（`84c38889` + 返工 `88454111`）。
- 审查方式：只读。材料：`rereview_obs_newui_fix/`（overall.diff、rework.diff、commits.txt、files/@88454111、base/@b058087e）；上次报告 `SubRec-obs-newui-fix-review.md`（Fail，P1×1、P2×3、P3×6）；上下文另用上一轮 `git archive` 导出的 `.tmp_newui_fix_probe/src_fix`（84c3888，冻结头与 88454111 一致）只读参考。
- 探针：仅在 `/workspace/claude-run/work/.tmp_newui_rereview_probe/` 下进行。未触碰源仓库、未派生子代理、未访问远程电脑。


## 模块 A：CAPI（P1-1 回退部分 / P2-1）

### A.1 512 样本容差是否完整回退
- `files/tools/asr_host/capi/subrec_asr_capi.cpp:451` 循环条件恢复为 `m_end - keep >= m_maxSegment`（与基线 `base/...:450` 语义一致，仅多了 `m_maxSegment > 0`），`kVadFrame` 不再出现在强切条件中。`diff base files` 只剩 3 处：`:143` validConfig 新条件、`:451-453` 守卫/`cut`、`:456` `keep = cut`。
- 原 `capi_vad_max_segment_emits_before_frame_boundary`（160000-180 样本即强切）已删除，`tests/asr_host/CMakeLists.txt:269-272` 改为注册 `capi_vad_max_segment_rejects_small_value`。
- 探针实测（`.tmp_newui_rereview_probe/run_probe_out.txt`，88454111 的 CAPI + fake 引擎）：一次 accept 159488/159820/159999 样本 → flush 前 0 个定稿；160000/160001 → 恰好 1 个 `forced=1`、`end16k=160000` 的定稿。即“提前一帧强切”已彻底消失，行为回到基线。
- 与基线逐条对比（`out_base` 用 `base/` 的 CAPI 编同一探针）：除 validConfig 的 1–32 外，`probe_feed_boundaries` 全部 9 组输出（定稿数、forced 数、覆盖区间、末端）逐字相同 → **对可接受配置零行为回归**。

### A.2 `cut <= keep` 守卫与 validConfig 边界（P2-1）
- `validConfig`（`:142-143`）：`vad_max_segment_ms >= 0 && (== 0 || > kVadFrame / kAsrSamplesPerMs)`；`kVadFrame=512`（`:36`，int64），`kAsrSamplesPerMs=16`（`subtitle/subtitle_types.h:27`），阈值 512/16=32，整数除法无截断误差。
- `subrec_asr_engine_create` 在 `:503` 先调 validConfig，失败返回 `SUBREC_ASR_E_INVALID_ARGUMENT(101)` 且 `*out=nullptr`。
- 边界实测（`probe_validconfig_boundaries`）：

| vad_max_segment_ms | INT32_MIN | -1000 | -1 | 0 | 1 | 2 | 16 | 31 | 32 | 33 | 34 | 100 | 10000 | 134217727/134217728 | INT32_MAX |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| create rc | 101 | 101 | 101 | 0 | 101 | 101 | 101 | 101 | 101 | 0 | 0 | 0 | 0 | 0 | 0 |

- 前进性：可接受配置下 `m_maxSegment >= 33*16 = 528 > kVadFrame`；循环条件 `m_end - keep >= m_maxSegment` 推出 `keep + m_maxSegment <= m_end`，故 `cut = keep + m_maxSegment > keep`，每轮严格前进；`:453 if (cut <= keep) break;` 与 `std::min(..., m_end)` 在数学上不可达，属纯防御代码，无害。`m_maxSegment` 为 int64（`:207`），`keep + m_maxSegment` 上界 `limit + INT32_MAX*16 = INT64_MAX-512`（`:277` 的 accept 上限）不会溢出；`0` 走 EngineRequest 默认 15000 ms（`subtitle_types.h:68`），不会出现 `m_maxSegment == 0`。
- 非对齐值/小值实测（`probe_feed_boundaries`）：33 ms（528 样本，非 512 对齐）一次喂 4096 → 8 个定稿（7 forced），按 341 样本分块喂 48000 → 91 个定稿，`zero=0 gaps=0 overlong=0 covered=48000`；37 ms/512 块、100 ms/341 块、1000 ms、10000 ms+682、INT32_MAX 全部 <1 ms 返回、无零长段、无空洞、无超长段。原探针 `probe_max_32/16` 的死循环场景现在在 create 阶段即被拒绝。
- 回归用例：`asr_capi_tests` 6 个 fake 用例全部 PASS（`run_capi_tests.txt`，含新增 `capi_vad_max_segment_rejects_small_value`）。
- 小结：**P2-1 已关闭**。备注（不计级）：`subrec_asr_capi.h:65` 的字段注释未写明“0=默认，1–32 非法”，建议顺手补一句 ABI 文档；该头不在冻结范围但本次未改，不作为问题计数。


## 模块 B：P1-1 其余要求 / P2-2 / P3-6（诊断、AutoTest、服务会话回归、obs_gap_eval 兼容）

### B.1 根因纠正与 D5=B
- 根因：`commits.txt:8-14`（88454111 提交说明）已明确写出“音源约 17.7 s 才开始 + 连续说话 10 s 强切在 ~29.47 s 开始解码、约 1.06 s 后才完成、晚于 30 s 停止；不是 180 样本缺口”，并回退 512 容差。与上一轮第 1 章结论一致。84c38889 的旧说明已在历史中无法改写，但被后继提交明确更正，可接受。
- D5=B：`overall.diff` 中没有任何 `asr/streamModelId`、`request.stream`、流式开关或默认值改动（`grep stream overall.diff` 仅命中测试名与既有 diag 变量）；`files/subtitle/service/subtitle_service.cpp:455` 仍是 `cfg->value("asr/streamModelId", QString{})`（空=关闭草稿）。**未擅自改动 D5=B 默认关闭流式草稿。**

### B.2 受控音源/时长要求（P1-1 第 2、5 项）——**未落地**
- 本区间 16 个文件中没有 `tools/run_obs_shortfall_matrix.ps1`、PC3 冒烟脚本或任何文档改动（`commits.txt:27-43` 的 stat；`overall.diff` 无 .ps1/.md）。
- `capture/autotest_subtitle.h:159-160` 录制时长仍只取 `SUBREC_AUTOTEST_RECORD_MS`（默认 15000），没有“首句开始 + maxSegmentMs + 解码预算 + 250 ms”的下限校验或告警；判定 `:317` 仍以 `sawLine` 为硬条件。
- 也没有 PC3 新 UI T1/G1（受控音源）≥3 次 `currentLine= true` 的复测证据。
- 结论：按同一冒烟（环境音、30 s）重跑，`currentLine` 仍会是 false（只是现在多了 `noFinalDuringLive= true` 标注）。代码层面的“无效修复”已撤回，但问题 1 的关闭条件没有满足 → 记为残留 **P2（R-P2-1）**，见第 3 节。

### B.3 AutoTest 诊断（`capture/autotest_subtitle.h`，P1-1 第 4 项 / P3-6）
- `:206-219`：`currentLineChanged` 上新增 `observeCurrentLineChanged`，首次非空时记录 `firstNonEmptyCurrentLineChangedUtcMs` 并打印 `[AutoTest] firstNonEmptyCurrentLineChanged utcMs=`；`phase == Recording` 时置 `sawLine`。与 `:301` 的 100 ms 轮询并存，只会更灵敏，不改变 PASS 语义。连接在 GUI 线程（`service` 与 `owner` 同线程，直连），无竞态。
- `:230-246`：只在 `state()=="done"` 时输出 `currentLine= … cues= … dropped= … firstNonEmptyCurrentLineChangedUtcMs= … noFinalDuringLive= …`，并在 `noFinalDuringLive` 时补一条 `qWarning`。
- **语义问题（P3，见 N-P3-2）**：`noFinalDuringLive = cueCount > 0 && \!sawLine`（`:240`）只用 AutoTest 侧信息，“定稿晚于 Live”与“Live 期有定稿但信号链断了”两种情况都会得到 `true`，名字承诺的区分能力并不存在；真正能区分的是会话日志里的 `[SubDiag:obs] final … state=live shown=1`。需要在 PC3 分析时把两者联合判读，或改名为 `noLineDuringLive` 并在输出中带上 Live 期 `shown=1` 定稿计数。
- 小瑕疵：Finishing 阶段（AutoTest 已 `stop()`、服务尚未 `endRecording` 的 ~125 ms 窗口，现场 06.202→06.327）出现的非空行会记录 `firstNonEmpty…` 但不计入 `sawLine`，可借此识别“擦线”情况，属正向改进。

### B.4 会话/工作线程诊断（P3-6）
- `subtitle/service/subtitle_session.cpp:194-209`：每条定稿一行 `[SubDiag:obs] final job= id= begin16k= end16k= forced= decodeMs= utcMs= state= shown=`，字段与上轮修复要求逐项一致；`segmentId` 先取再传给 `merger->onFinal`（`:194,207`），与原 `nextSegment++` 语义一致；`stateName()`（`:85-89`）是对原两处三元表达式的等价提取，`logObsTick`/`report` 输出不变。`shown = state==Live && end16k > lastBoundary`（`:196`）与 `display()` 的 `show` 条件（`:143`）同构。
- `subtitle/runtime/live_asr_worker.cpp:334-344`：`steady_clock` 计 accept 耗时，>200 ms 时经 `diagnostic::log` 打 `[SubDiag:obs] slowAccept acceptMs= first16k= count=`；`check(status)` 顺延到日志之后，状态判定与 rtf/fed16k 计算不变。`diagnostic_log.h` 为 header-only inline，`SubtitleService` 构造时已把 sink 指向 `qInfo().noquote()`（`subtitle_service.cpp:197`），无新增链接依赖。
- 实测（`.tmp_newui_rereview_probe/svc`，Linux g++ + Qt 6.8.2，88454111 的 subtitle 源码 + 新测试）：late-final 用例日志出现 3 条 `final … state=finishing shown=0`，live 用例出现 3 条 `state=live shown=1`，格式正确。

### B.5 obs_gap_eval.py 兼容性（逐行核对 + python3 实测）
- 解析入口 `tools/subtitle_eval/obs_gap_eval.py:128-238`：
  - `:168-170` tick 判定 `\btick\b`：新 `final`/`slowAccept` 行不含单词 tick，不会混入 ticks。
  - `:171-174` drops 判定单词 `dropped`/`gap`：新行无此单词。
  - `:175-178` failures 判定 `"code" in fields`：新行键为 `job,id,begin16k,…,shown` / `acceptMs,first16k,count`，无 `code`。
  - `:215-221` `final_events`：解析器本就预留了 `[SubDiag:obs] … final … utcMs=` 形式，新 final 行被收集为 `wallMs=utcMs, wallUs=None`；唯一消费者 `_pause_final_latencies`（`:1879-1902`）只用带 `wallUs` 的事件，`common_us` 为空 → 返回 `[]`，与改动前（无 final 行）结果完全相同，不会产生伪指标。
  - `[AutoTest] subtitle currentLine= … noFinalDuringLive=` 与 `[AutoTest] firstNonEmptyCurrentLineChanged utcMs=` 两行：不含 `[SubDiag:*]`、不含 `result=`，不会被 `_AUTOTEST_RESULT_RE`（`:53-55`）或 autotest 采集命中。
- 实测（`.tmp_newui_rereview_probe/obs_log_sample.txt`，按真实 Qt 输出格式构造 tick/slowAccept/final/AutoTest 各行）：含新行与去掉新行两份日志的 `ticks/drops/failures/autotest_verdict/autotest_results/autotest/pause_events/on_failed/terminated/autotest_bytes` 全部 SAME；新增仅 `final_events` 1 条（不参与任何指标）。**完全兼容。**

### B.6 P2-2 两条新增回归（`tests/subtitle_service/session_tests.cpp:397-452`）
- 配套：`tests/subtitle_runtime/fake_asr_backend.h:28,67-70` 的 `finalOnAccept`（默认 false，仅非流式时每次 accept 出一条定稿），`hold` 在 `++accepts` 之后自旋（`:52-55`）；`tests/subtitle_service/CMakeLists.txt:51-57` 两条新用例已注册（TIMEOUT 20，标签 `subtitle;service;obs`，`subrec_configure_tests()` 会追加 `ci`，因此进入 Windows CI 的 `-L ^ci$` 集合）。
- `obs_late_final_after_end_is_not_published`：`hold=true` → 等 `accepts>0`（worker 已卡在 accept 内，即“解码在 Live 期开始”）→ `endRecording(false)` → 放行。会话与 `ServiceWorker` 同线程（`subtitle_service.cpp:363` 以 worker 为 parent），`end` 先入队、定稿后入队，FIFO 保证定稿在 Finishing 到达；服务层 `recording=false` 在 GUI 线程同步置位，闸门确定。**实测 30/30 PASS，90 条定稿全部 `state=finishing shown=0`，无 flaky。**
- `obs_live_final_is_observed_within_one_tick`：实测 60/60 顺序 PASS、40/40 在 8 个满载忙循环下 PASS；插桩测得 elapsed 稳定在 302 ms（30 次中 28 次 302、1 次 252、1 次 303），即 lineTimer 首个 250 ms tick + QTRY 50 ms 轮询粒度。余量依赖“会话启动 + 首块定稿在服务构造后约 245 ms 内到达”，一旦错过首个 tick 就会在 ~550 ms 观察到而失败；Windows runner 冷启动/杀软扫描时余量更小（P3，见 N-P3-3）。
- 基线对照（把 `subtitle_service.cpp/subtitle_session.cpp/live_asr_worker.cpp` 换成 `base/` 版本重编）：两条新用例在基线上**同样 PASS**（`base_run_*.txt`）；只有旧用例 `:387` 的“失败后立即清空”在基线上红。说明这两条是“按设计行为的表征测试”——本问题本来就不是服务端缺陷，所以无法“先红后绿”，这一点可以接受，但提交说明没有写明。
- 不足（P3，见 N-P3-1）：late-final 用例只断言“没发布”，没有断言“确实有一条晚到定稿产生”（例如断言出现 `final … state=finishing shown=0` 或 `.srt.part` 有 cue），且用 `endRecording(false)`（取消路径）而不是现场的 `endRecording(true)`→`done`+`cues>0` 路径；`:426-427` 的本地 `noFinalDuringLive` 与前两条断言同义反复，没有复用 `autotest_subtitle.h:240` 的判定式。
- 其它既有 obs 用例在 88454111 上实测 PASS：`session_obs_nonstream_final_updates_current_split`、`obs_vad_final_updates_current_line_and_clears_on_splice`、`obs_vad_final_current_line_clears_on_end_failure_and_cancel`、`session_dropped_ranges_logged`、`session_obs_tick_diagnostics`、`session_pts_gap_followed_by_lag_drops_are_classified`、`service_shutdown_while_finishing`、`service_shutdown_drains_recording`、`service_cancel_preserves_part`、`service_backend_failure_preserves_part`。`service_pipeline_switch_obs_legacy` 在本探针中失败（`session_tests.cpp:884` `tap` 为空），原因是探针未构建 legacy 用的 `subrec-asr` 宿主（`ASR_EXE` 指向不存在的文件），属环境限制，不作为回归证据。
- 小结：**P2-2 部分关闭**，确定性和可靠性达标；剩余问题降为 P3（N-P3-1、N-P3-3）。


## 模块 C：P2-3（Windows CI + 真实建窗/销毁回归）/ P3-1 / P3-2 / P3-3

### C.1 `.github/workflows/windows-build.yml:336-346` 新步骤逐行核查
| 行 | 内容 | 核查结论 |
|---|---|---|
| 336-337 | 步骤名；`if: \!(workflow_dispatch && fast)` | 与上一步 `Compile subtitle UI hooks`（`:318-334`，同条件）一致，`build/ci-subtitle-ui` 一定已配置 |
| 338-341 | `shell: pwsh`；`QT_QPA_PLATFORM=offscreen`、`QSG_RHI_BACKEND=software` | 与 tests/ui 各用例自带的 ENVIRONMENT 一致；Qt mingw 套件自带 qoffscreen 插件；`jurplel/install-qt-action`（`:176-185`）已把 Qt bin 放进 PATH，`:187-191` 已放 MinGW bin → 运行期 DLL/插件可解析 |
| 343 | `cmake --build build/ci-subtitle-ui --target subrec_ui_test_build --parallel` | `build/ci-subtitle-ui` 以 `SUBREC_BUILD_LIFECYCLE_TESTS=ON`+`SUBREC_BUILD_NEW_UI=ON` 配置（`:323-331`），满足根 `CMakeLists.txt:141-160` 创建 ExternalProject `subrec_ui_test_build` 的条件；ExternalProject 透传 Ninja、`CMAKE_PREFIX_PATH`、`Qt6_DIR`、`CMAKE_CXX_COMPILER`、`CMAKE_BUILD_TYPE`，独立工程不与生产 `shell_module` 冲突（`tests/ui/CMakeLists.txt:38-55`）。注意：这会编译整个 tests/ui（`ui_interface_smoke`、`ui_controls_tests`… 全部），首次在 windows-build 里构建，耗时增加数分钟；同源码已由 `ui-tests.yml` 的 `ui-windows` job（见下）以 `-Werror` 在 Windows 上构建，编译风险低 |
| 344 | `$LASTEXITCODE` 检查 | 正确 |
| 345-346 | `ctest --test-dir build/ci-subtitle-ui/ui-tests -R '^taskbar_overlay_tests$' --output-on-failure --no-tests=error` | 目录与 `CMakeLists.txt:148` 的 `subrec_ui_test_dir` 一致；用例名来自 `tests/ui/tests_zcode.cmake` 的 `subrec_ui_add_zcode_test(taskbar_overlay_tests)`（本区间未改；以工作区 12-19 的仓库只读副本 `T24-codex-rereview-repo/tests/ui/tests_zcode.cmake:24` 为证），正则可匹配，`--no-tests=error` 不会误触发；单配置 Ninja 无需 `-C`。pwsh 中 ctest 失败返回非 0，步骤失败 |
| — | 无 artifact/缓存依赖 | 不依赖上传产物；Qt 缓存沿用 `:185` |

**能否一次跑通：不能。** 构建与 ctest 编排本身没有问题，但被测程序在 Windows 上必然返回 1（见 C.2），该步骤会确定性失败。由于它位于 `Configure new UI integration`/`Deploy`/打包/发布等步骤之前且没有 `continue-on-error`，整个 `build` job 变红并阻断后续打包与 tag 发布 → **新增 P1（N-P1-1）**。

### C.2 `tests/ui/taskbar_overlay_tests.cpp:143-164` 新回归
- 新块：`new QWindow` → 装 `SurfaceCounter` → `create()` → `attachWindow` → `destroy()` → 断言 → `delete`。
- **`:154-157`（仅 Windows 编译）断言 `handleWasNullDuringDestroy`，即“在 SurfaceAboutToBeDestroyed 期间 `QWindow::handle()` 为空”——这与 Qt 语义相反。** `QWindowPrivate::destroy()` 先发送 `SurfaceAboutToBeDestroyed`，之后才 `delete std::exchange(platformWindow, nullptr)`；该顺序在 QtGui 通用代码中，与平台插件无关（CI 又强制 offscreen）。
  - 实测 1（`.tmp_newui_rereview_probe/qt/destroy_probe.txt`，Qt 6.8.2 offscreen）：`after create: handle=1`；`SurfaceAboutToBeDestroyed` 时 `handleNonNullAtAbout=1`；`after destroy: handle=0`。
  - 实测 2：把同一测试的 `:154` 由 `#ifdef Q_OS_WIN` 改为在 Linux 也启用，用 88454111 的 `shell/taskbar_overlay.cpp` 编译运行 → `FAIL: QWindow::handle() is null during SurfaceAboutToBeDestroyed`，`rc=1`（`main` 末尾 `return g_failures == 0 ? 0 : 1`，`:226-227`）。原样（Linux 分支）则 `all checks passed rc=0`。
  - 若 `ui-tests.yml` 仍在（12-19 副本中存在 `ui-windows` job：Windows+Qt 6.8.0+MinGW 构建 tests/ui 并 `ctest --test-dir build-ui` 全量运行），该 job 同样会红。
- **覆盖面（P2-3 残留）**：上一轮要求覆盖“销毁时 `platformWindow` 已置空、原生过滤器在 `DestroyWindow` 派发消息中取 `winId()` 重建窗口”的真实路径。新块在 offscreen 下根本没有原生消息流经 `TaskbarCreatedFilter`，也没有在 `handle()==nullptr` 时调用 `hwndFor()`；用 `base/shell/taskbar_overlay.cpp` 编译同一新块（去掉 84c38889 已有的 QPointer 用例以免其 UAF 段错误）→ `all checks passed rc=0`，**在基线上同样为绿，无法区分修复前后**。可行的确定性做法：保持窗口已 attach、`destroy()` 之后（此时 `handle()==nullptr`），在 Windows 上直接调用 `QAbstractEventDispatcher::instance()->filterNativeEvent("windows_generic_MSG", &msg, &r)`，`msg.message` 分别取 `WM_DPICHANGED` 与 `RegisterWindowMessageW(L"TaskbarButtonCreated")`，断言 `SurfaceCounter::created` 不增加、`handle()` 仍为空（基线 `hwndFor()` 会经 `winId()`→`create()` 使 `created+1`，先红后绿）。
- 其它断言（`:149,153,158-163`）在 Linux 实测通过；`-Wall -Wextra -Werror` 编译该测试与 `taskbar_overlay.cpp` 均无告警。
- 小结：**P2-3 部分关闭**（CI 接线正确；回归既不能在 Windows 跑通，也不能复现真实崩溃路径），残留 R-P2-2 + 新增 N-P1-1。

### C.3 P3-1：`closingDown()` 守卫
- `grep closingDown files/shell/taskbar_overlay.cpp` → 0 处（原 `:110,132,152-153,240-245,256-259,301,307` 全部删除）。`attachWindow` 恢复为简单的 `if (d->window == window) return;`（`:238-239`）。`hwndFor()` 注释（`:132-133`）与 `attachWindow` 注释（`:250-251`）写明 `handle()` 守卫 + main.cpp 提前解绑才是防线。保留的防线：`QPointer<QWindow>`（`:86`）、`hwndFor()` 的 `handle()` 判空（`:134`）、原生过滤器先判 `window`（`:110`）与 TaskbarButtonCreated 的 `handle()` 判空（`:114`）、`SurfaceAboutToBeDestroyed` 只清 `haveHwnd`（`:288-291`）、`SurfaceCreated/WinIdChange` 需 `handle()` 非空（`:292-303`）、析构里判 `QCoreApplication::instance()`（`:219`）。**已关闭**，无新回归。

### C.4 P3-2：main.cpp 宏对称
- 解绑 `main.cpp:1521-1526` 现为单层 `#ifdef SUBREC_HAS_NEW_UI` + `if (useNewUi)`，与挂接 `:1451-1463` 同条件；`hotkeyController`/`taskbarOverlay` 声明于 `:1268,1278`，位于 `:1191-1348` 的 `#ifdef SUBREC_HAS_NEW_UI` 区内；`useNewUi` 在 SUBTITLE 开/关两支都有定义（`:1396`、`:1404/1407`）→ NEW_UI=ON+SUBTITLE=OFF 也能编译并解绑。`diff base/main.cpp files/main.cpp` 只有这 6 行新增。**已关闭。**
- 连带改动：为让该 6 行不破坏 OFF 等价检查，`tests/subtitle_pipeline/check_off_equivalence.py:41-45` 把**所有** `#ifdef SUBREC_HAS_NEW_UI` 分支也当作“OFF 时不存在”。实测（`.tmp_newui_rereview_probe/offeq/`，冻结基线 `8372678:main.cpp` 取自工作区只读仓库副本）：旧检查器对 b058087 main.cpp PASS、对 88454111 main.cpp FAIL（正是这 6 行）；新检查器两者都 PASS；但 88454111 main.cpp 的有效 OFF 文本从 1363 行降到 1090 行——16 个 NEW_UI 块（273 行）整体退出守卫，`SOURCES` 里的 `ui/backend/floating_bar_view.*` 同理。该检查器不在 CI 中运行（仅 `docs/subtitle/t23-release-checklist.md` 引用），也不涉及当前行语义，但它是“subtitle OFF 构建字节等价于冻结基线”的冻结守卫，放宽范围远大于需要且提交说明未披露 → **N-P3-4**。

### C.5 P3-3：`HotkeyController::detach()`
- `ui/backend/hotkey_controller.cpp:95-103`：只做 `disconnect(hotkeys_, nullptr, this, nullptr)`、`removeEventFilter`、两个指针置空；不读 `ui.ini`、不 `emit bindingsChanged()`，因此退出期不会触发 `main.cpp:1485` 的托盘回调。
- 野指针：`hotkeys_`、`window_` 均为 `QPointer`（`hotkey_controller.h:102,110`），对象先死也安全；重复调用：第二次两个指针都为空，纯 no-op；析构 `:48-54` 调 `cancelCapture(); detach();`，attach `:68-72` 先 `cancelCapture()` 再 `detach()`，与原内联逻辑等价。
- 细节（不计级）：main.cpp `:1524` 直接 `detach()` 而不先 `cancelCapture()`，若用户退出时正处于快捷键录入状态，`GlobalHotkeys::suspend()` 不会被 `resume()`（`hotkeys_` 已置空）；进程随即退出，无实际影响。
- `hotkey_controller.h` 位于 `ui/backend/`，不在冻结模式内（见模块 E）。**已关闭。**


## 模块 D：P3-4（legacy 当前行语义隔离）/ P3-5（shutdown 清空）

### D.1 `subtitle/service/subtitle_service.cpp`（`diff -U2 base files` 逐段，`currentObs == false` 即 legacy）
| 路径 | 基线 b058087 | 88454111 legacy 分支 | 88454111 OBS 分支 | legacy 是否等价 |
|---|---|---|---|---|
| runner `stateChanged` state≥3（`:210-214`） | 不清 | 不清（`if (currentObs)`） | 实际不经此路（OBS 不走 runner） | 等价 |
| `jobFailed` poison（`:222-227`） | 不清 | 不清 | `clearCurrentLine()` | 等价 |
| `jobFailed` 其它（`:232-233`） | 清 pending | 清 pending（`else` 分支） | `clearCurrentLine()` | 等价 |
| runner `currentSplitChanged`（`:236-243`） | `pending = c/t`（拷贝） | 同（84c38889 的 `std::move` 已改回拷贝；空 split 立即清仅限 OBS） | 空则立即清 | 等价 |
| `levelChanged` L≥2（`:248-251`） | 清 pending | 清 pending | `clearCurrentLine()` | 等价 |
| `lineTimer` 回调（`:255-259`） | 内联比较+发布 | 已恢复为基线内联写法（不在 diff 中） | 同 | 等价 |
| `finished`（`:271-281`） | 清 pending，`changed` | 清 pending，`changed` | `reason.clear()`+`clearCurrentLine()` | 等价 |
| `beginRecording`（`:476-486`） | 两者都清 pending | 清 pending（移入 `else`，前一行只是取局部变量） | `clearCurrentLine()` | 等价 |
| `endRecording`（`:499-503`） | legacy 不清 | 不清 | `clearCurrentLine()` | 等价 |
| `cancelCurrent`（`:553-560`） | legacy 不清 | 不清 | `recording=false`+`clearCurrentLine()` | 等价 |
| `shutdown`（`:564-575`） | 不清、timer 继续 | **停 `lineTimer` + `clearCurrentLine()`** | 同 | **有意变化**（P3-5 要求，见 D.2） |
- `publishPendingLine()` 已删除；`clearCurrentLine()`（`:318-323`）与 `obsFailed`（`:311`）、`beginObs` 连接（`:373-381`）只在 OBS 路径使用。
- `subtitle/service/subtitle_session.cpp`、`subtitle/runtime/live_asr_worker.cpp` 只被 OBS 会话使用（`LiveAsrWorker` 的引用仅出现在 `subtitle_session.*` 与 `subtitle/runtime/*`，legacy 的 `subtitle_job_runner.cpp` 不引用），改动仅为诊断日志与 `stateName()` 提取，不改变任何显示/清空条件。
- `tests/subtitle_pipeline/check_off_equivalence.py` 是静态文本比较工具，不参与运行期当前行语义；其放宽问题见 C.4 / N-P3-4。
- 小结：除 shutdown 外 legacy 当前行行为与基线逐路径等价 → **P3-4 已关闭**。备注：提交说明 `commits.txt:16-17` 的 “preserve legacy … byte-for-byte” 措辞不完全准确（shutdown 对 legacy 也生效），建议在 PR 说明中点明。

### D.2 `shutdown()` 清空（P3-5）
- `:564-575`：`recording=false` → `lineTimer.stop()` → `clearCurrentLine()` → `closing=true`，顺序符合上一轮要求（先清后置 closing）。`lineTimer` 是 `ServiceState` 成员（`:327`），`shutdown()` 在 GUI 线程调用，`stop()` 线程归属正确；`closing=true` 之后所有入口（`:390,431,497,509,514,519,523,554,562,564`）都直接返回，停表不会影响后续功能。legacy 在 shutdown 后 runner 迟到的 split 只会写 pending，不会再被发布，属预期。
- 对 legacy 的影响：退出时多发一次空的 `currentLineChanged`（若当时有行）。核对工作区只读副本中 legacy 用例 `service_throttle`（`tests/subtitle_service/service_tests.cpp` 中连接的 lambda 断言 `currentLine == confirmed + tentative`）：空行满足该等式，不会误报。
- 实测：`service_shutdown_while_finishing`、`service_shutdown_drains_recording` 在 88454111 上 PASS。**P3-5 已关闭。**


## 模块 E：全局红线

- **冻结头 / QML**：`overall.diff`（17 个文件）与 `rework.diff`（16 个文件）的全部路径逐一按冻结模式 `subtitle/*.h`、`subtitle/**/*.h`、`tools/asr_host/src/*.h`、`*audio_tap.h`、`*engine_fake.h`、`*.qml`、`qml/**`、`ui/qml/**` 匹配（`*` 跨目录，同 git 默认 pathspec）→ **0 命中**。区间内改到的 3 个 .h：
  - `capture/autotest_subtitle.h`：AutoTest 钩子头，位于 `capture/`，不在冻结范围；仅在测试钩子构建里编译。
  - `tests/subtitle_runtime/fake_asr_backend.h`：测试替身，不在 `subtitle/` 下，也不是 `*engine_fake.h`；`finalOnAccept` 默认 false，既有用例不受影响。
  - `ui/backend/hotkey_controller.h`：新 UI 后端，非冻结；只新增 `void detach();` 一行，ABI 内部使用。
  - 另外，快照中 `files/subtitle/service/subtitle_service.h`、`subtitle_session.h`、`subtitle/runtime/live_asr_worker.h` 与上一轮 84c3888 导出副本逐字节相同（`cmp`），D4=A 冻结属性未变。
- **legacy 管线**：见模块 D，除 shutdown（P3-5 要求的有意变化）外逐路径等价；legacy 宿主 `tools/asr_host/src/*` 0 改动；CAPI 只改 `subrec_asr_capi.cpp`，`subrec_asr_capi.h` ABI 不变。
- **D5=B**：未改流式默认（B.1）。
- **旧 UI 路径**：main.cpp 唯一改动在 `#ifdef SUBREC_HAS_NEW_UI` + `if (useNewUi)` 内，旧 UI 与 NEW_UI=OFF 构建字节级不变（旧 OFF 检查器对 NEW_UI=OFF 的有效文本仍 PASS）。


## 汇总核对

### 收口验证表
| 编号 | 上轮问题 | 本轮状态 | 关键证据 |
|---|---|---|---|
| P1-1 | 根因误判、512 容差修复无效 | **部分关闭** | ✔ 容差完整回退（`subrec_asr_capi.cpp:451`；探针 159488/159820/159999 样本 flush 前 0 定稿、160000 恰好 1 条 forced）；✔ 根因在 `commits.txt:8-14` 纠正；✔ D5=B 未动（`subtitle_service.cpp:455`）；✔ `[SubDiag:obs] final/slowAccept` + AutoTest `firstNonEmpty…/noFinalDuringLive` 已落地（但 `noFinalDuringLive` 区分不了信号断链，N-P3-2）；✘ 受控音源/录制时长下限/PC3 ≥3 次复测均未落地（R-P2-1） |
| P2-1 | 小 maxSegment 死循环 | **已关闭** | `validConfig` `:143` 拒绝 1–32（实测 INT32_MIN…32→101，0/33/…/INT32_MAX→0）；`:451-456` 每轮严格前进、无溢出；33/37/100/1000/10000/INT32_MAX 喂料均 <1 ms、无零长/空洞/超长段；与基线输出逐字一致；6 个 CAPI 用例全 PASS |
| P2-2 | 回归未复现真实失败路径 | **部分关闭（残留仅 P3）** | late-final 用例确定性复现“Live 期开始解码、停止后才出定稿”（30/30 PASS，90 条定稿均 `state=finishing shown=0`）；live 可见性用例 60/60 + 满载 40/40 PASS，实测 302 ms；两条在基线上同样 PASS（表征测试，可接受但未在提交说明中写明）；断言偏弱/余量依赖首个 tick 见 N-P3-1、N-P3-3 |
| P2-3 | Windows 回归不在 CI、未覆盖真实路径 | **部分关闭** | CI 接线（目标、目录、正则、环境、`--no-tests=error`）正确；但 `taskbar_overlay_tests.cpp:154-157` 断言与 Qt 销毁顺序相反，Windows 上必然 `rc=1` → N-P1-1；新块在 offscreen 下不经过原生过滤器、在基线上同样全绿 → R-P2-2 |
| P3-1 | closingDown 守卫无效 | **已关闭** | `taskbar_overlay.cpp` 中 0 处 `closingDown`；注释写明 `handle()` 守卫与提前解绑才是防线 |
| P3-2 | main.cpp 宏不对称 | **已关闭** | `main.cpp:1521-1526` 单层 `#ifdef SUBREC_HAS_NEW_UI`；连带的检查器放宽见 N-P3-4 |
| P3-3 | attach(nullptr,nullptr) 有副作用 | **已关闭** | `hotkey_controller.cpp:95-103` 无设置读取/无信号；QPointer 成员；重复调用安全 |
| P3-4 | legacy 当前行语义被改 | **已关闭** | 模块 D 表：除 shutdown（P3-5 有意变化）外 legacy 各路径与基线等价 |
| P3-5 | shutdown 不清当前行 | **已关闭** | `subtitle_service.cpp:569-572`：停表、清行、再置 closing |
| P3-6 | 缺逐条定稿诊断 | **已关闭** | `subtitle_session.cpp:197-206`、`live_asr_worker.cpp:334-340`、`autotest_subtitle.h:206-219,240-246`；obs_gap_eval.py 解析结果不变（B.5） |

### 残留与新增问题

#### N-P1-1【P1，新增】新增的 Windows CI 步骤必然失败，阻断 build job 与后续打包/发布
- 位置：`tests/ui/taskbar_overlay_tests.cpp:154-157`（`#ifdef Q_OS_WIN` 下 `check(surfaces.handleWasNullDuringDestroy, …)`）；触发点 `.github/workflows/windows-build.yml:336-346`。
- 失败场景：Qt 的 `QWindowPrivate::destroy()` 在发送 `SurfaceAboutToBeDestroyed` 时 `platformWindow` 仍非空（之后才 `std::exchange(platformWindow, nullptr)`），所以 `handle()\!=nullptr`，`handleWasNullDuringDestroy=false` → `g_failures=1` → 进程返回 1 → `ctest` 失败 → 步骤抛错，`build` job 变红，其后的 `Configure new UI integration`、`Deploy`、打包、tag 发布全部不执行；若 `ui-tests.yml` 的 `ui-windows` job 仍在，也会红。实测：Qt 6.8.2 offscreen 探针 `handleNonNullAtAbout=1`；同一测试在 Linux 上强制启用该断言 → `FAIL … rc=1`。
- 修复要求：删除该断言，或改为符合 Qt 语义的断言（`SurfaceAboutToBeDestroyed` 时 `handle()` 仍非空、`destroy()` 返回后为空）；推送前在 Windows 上实际跑通 `taskbar_overlay_tests`（CI 该步骤绿灯截图/链接写入 PR）。

#### R-P2-1【P2，P1-1 残留】受控音源、录制时长下限与 PC3 复测未落地
- 位置：`capture/autotest_subtitle.h:159-160`（录制时长仅取 `SUBREC_AUTOTEST_RECORD_MS`，默认 15000，无下限校验）、`:317`（仍以 `sawLine` 为硬判据）；`tools/run_obs_shortfall_matrix.ps1`（本区间未改）。
- 失败场景：PC3 按原方式（环境音、语音 ~19.5 s 才开始、连续说话、30 s 录制）复测，10 s 强切解码仍在停止后完成，结果仍是 `currentLine= false`（附 `noFinalDuringLive= true`），问题 1 无法关闭。
- 修复要求：冒烟脚本在开始录制前播放已知测试音频（语音 0–2 s 内开始、句间停顿 ≥500 ms），或启动前确认系统音频已在播放；`SUBREC_AUTOTEST_RECORD_MS ≥ 首句开始 + asr/maxSegmentMs + 2000 + 250`，并建议 AutoTest 在 `recordMs` 低于 `maxSegmentMs + 2250` 时输出告警；在 PC3 新 UI 下复测 T1/G1 ≥3 次 `currentLine= true` 并附日志（含 `[SubDiag:obs] final … state=live shown=1`）。

#### R-P2-2【P2，P2-3 残留】退出期崩溃路径仍无“先红后绿”的回归
- 位置：`tests/ui/taskbar_overlay_tests.cpp:143-164`。
- 失败场景：offscreen 下没有原生消息流经 `TaskbarCreatedFilter`，新块也不在 `handle()==nullptr` 时触发 `hwndFor()`；把 `shell/taskbar_overlay.cpp` 换回基线后该块仍全绿（实测 rc=0），无法防止 `hwndFor()` 的 `handle()` 守卫被删或回退。
- 修复要求：在 Windows 分支里，窗口 attach 后 `destroy()`，再调用 `QAbstractEventDispatcher::instance()->filterNativeEvent("windows_generic_MSG", &msg, &r)`（`msg.message` 取 `WM_DPICHANGED` 与 `TaskbarButtonCreated`），断言 `SurfaceCounter::created` 不变、`handle()` 仍为空；在基线代码上验证为红。PC3 退出复测（≥3 次无 `CreateWindowEx failed`/WER 1000，最好附 dump 栈）仍是问题 2 的关闭条件。

#### N-P3-1【P3】late-final 用例断言偏弱、未走现场路径
- 位置：`tests/subtitle_service/session_tests.cpp:397-428`（`:420` `endRecording(false)`，`:426-427` 本地同义反复）。
- 问题：只断言“没发布”，不断言“确有晚到定稿”；若 fake 将来不再出定稿，用例会静默变成空测。现场是 `endRecording(true)` → `done` + `cues>0`。
- 修复要求：改用 `endRecording(true)` 并等 `done`，断言 SRT cue ≥1（或捕获 `[SubDiag:obs] final … state=finishing shown=0`），并用与 `autotest_subtitle.h:240` 相同的公式计算 `noFinalDuringLive`。

#### N-P3-2【P3】`noFinalDuringLive` 名不副实
- 位置：`capture/autotest_subtitle.h:240-246`。
- 问题：`cueCount > 0 && \!sawLine` 在“定稿晚到”和“Live 期已有 `shown=1` 定稿但信号链断”两种情况下都为 true，达不到上轮“与信号断链区分”的目的，容易再次误判。
- 修复要求：改名为 `noLineDuringLive`，或在 AutoTest 侧统计 Live 期 `shown=1` 定稿数（例如通过消息处理器计数 `[SubDiag:obs] final … shown=1`），只有该数为 0 时才报 `noFinalDuringLive`；至少在冒烟说明里写明需与 final 行联合判读。

#### N-P3-3【P3】Live 可见性用例的时间余量依赖首个 lineTimer tick
- 位置：`tests/subtitle_service/session_tests.cpp:446-448`。
- 问题：从 `feed()` 前开始计时，实测稳定为 ~302 ms（首个 250 ms tick + QTRY 50 ms 粒度），离 350 ms 上限只有约 50 ms；一旦会话启动和首条定稿错过服务构造后约 245 ms 的首个 tick，就会在 ~550 ms 才观察到而失败。该用例带 `ci` 标签，会在 Windows CI 中运行。
- 修复要求：改为从“定稿进入服务”（例如 `currentSplitChanged` 到达或 final 日志时间）起算，断言 ≤ 250 ms + 一个 tick；或把上限放宽到两个 tick 并保留 `sawLine` 断言。

#### N-P3-4【P3】OFF 等价检查器被整体放宽且未披露
- 位置：`tests/subtitle_pipeline/check_off_equivalence.py:4,43-45`。
- 问题：为容纳 main.cpp 的 6 行解绑，把所有 `#ifdef SUBREC_HAS_NEW_UI` 分支都视为 OFF 下不存在；88454111 main.cpp 的有效 OFF 文本从 1363 行降到 1090 行（16 个 NEW_UI 块退出守卫），`ui/backend/floating_bar_view.*` 同理；提交说明没有提到。
- 修复要求：只豁免这一处（例如加专用标记或按文件+块豁免），或者保留旧检查器、在 PR 中以“新 UI 构建的有意变化”记录并更新冻结说明。

### 不计级备注
- `subrec_asr_capi.h:65` 建议注明 `vad_max_segment_ms`：0=默认，1–32 非法；建议补一条 33 ms 可接受的 CAPI 用例（本轮探针已验证行为正确）。
- 提交说明 “legacy … byte-for-byte” 与 shutdown 对 legacy 也生效的事实不完全一致，PR 中应点明。
- `main.cpp:1524` 在 `detach()` 之前没有 `cancelCapture()`，退出时若处于快捷键录入，`GlobalHotkeys` 不会 `resume()`，进程随即退出，无实际影响。
- 本轮未执行：Windows/MinGW 实机构建与运行（N-P1-1 依据 QtGui 通用代码顺序 + 6.8.2 实测推断，CI 用 6.8.0，该顺序多年未变）；legacy `subtitle_d_service_*` 用例（需 fakehost，环境未搭）；PC3 现场复测。

### 最终计数
- P1：1（N-P1-1）
- P2：2（R-P2-1、R-P2-2）
- P3：4（N-P3-1 ~ N-P3-4）
- 结论：存在 P1/P2 → **Fail**。
