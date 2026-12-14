# AI 字幕：伪流式路径冻结声明与回归清单（T02）

依据：`SubRec-streaming-plan-schedule-v3.md` T02 行（评审合并结果 + 冻结伪流式）；用户 G0 批准（v3 计划，只做方案 C，定稿保持 SenseVoice，接受止损规则 D6）；O14 冻结分析；O16 报告（B1/B2/B2b）。
冻结基线：集成分支 `ai-subtitle-stream-t02` 上的 **`89902bd`**（T01 合并结果）。本地 tag：`baseline-pseudo-stream-frozen`（打在加入本文档的提交上，代码与 `89902bd` 相同）。

## 1. 冻结声明

### 1.1 冻结什么

从 `89902bd` 起，**伪流式路径**（SenseVoice 离线识别 + SSM 定时 partial + LocalAgreement 确认 + final 定稿）作为方案 C 的**回退路径**冻结。下列文件中与该路径有关的行为冻结：

| 层 | 冻结的行为 | 主要文件 |
|---|---|---|
| host：partial/final 流程 | `decodeLoopLive`：SSM 按 `partialIntervalMs` 出 partial（发 `Busy{"partial", b16k, e16k=committed}` → 识别 → `PartialMsg`，段内 `seq` 从 0 连续递增）；VAD 端点 / `maxSegmentMs` 强切 / splice / finish 时出 final；quiet-watermark progress；`setLevel.partialIntervalMs` 原样交给 SSM（`host_runtime.cpp:420`） | `tools/asr_host/src/host_runtime.cpp`、`segment_state_machine.cpp`、`spool_tail_reader.cpp`、`protocol_io.cpp` |
| host：B1 隔离 | partial 识别失败只丢弃这一次 partial：不发 error、不中止 Job、不占 seq、不计 decodeMs 与 O8 预算；`partialErrors` 进 summary，每 5 s 窗口最多一行 `partial dropped`（`host_runtime.cpp:539-548`） | `host_runtime.cpp` |
| host：O8/R1 预算 | 单段 partial 总开销 ≤ 25% 音频（`onPartialDecoded`） | `segment_state_machine.cpp` |
| 引擎 | SenseVoice + Silero VAD（`engine_sherpa.cpp`）；fake 引擎的 partial 行为参数（`partialNoise`、`partialRegress`、`finalDiffers`）与测试钩子 `SUBREC_ASR_FAKE_PARTIAL_FAIL`（仅 `SUBREC_ASR_TEST_HOOKS=1` 时可用） | `engine_sherpa.cpp`、`engine_fake.cpp` |
| 协议 | `PartialMsg`、`Busy.kind=partial`、`SetLevel.partialIntervalMs`、`progress`、`final` 的字段与语义（见 `ipc-protocol.md`） | `subtitle/host/asr_protocol.*` |
| LocalAgreement | plan B（首单元 n=2、其余 n=3）、`confirmGuardMs`、标点 / 回退 / 冻结 / 重置规则 | `subtitle/live/local_agreement.cpp` |
| 合并与显示 | `SubtitleMerger`：onPartial/onFinal、L1 `freeze`、R2 `m_display->id <= f.id` 替换、`onHostRestarted`、`onSplice`；`SentenceFixer`；`SubtitleDocument`（段状态、毒段、resume 点、硬边界） | `subtitle/live/subtitle_merger.cpp`、`sentence_fixer.cpp`、`subtitle/core/*` |
| 降级 | `DegradeController` L0–L4 迁移规则与阈值（lag / rtf / sysCpu / rec / oom / restartExhausted），含 c7f6484 的 rec 证据判定（`RecordingHealthWindow`）；runner 非 L0 时下发 `partialIntervalMs=0` | `subtitle/live/degrade_controller.cpp`、`recording_health.cpp`、`subtitle_job_runner.cpp` |
| 看门狗 / 毒段 | `HostWatchdog` 心跳 / 段超时 `max(minDecodeTimeoutMs, 样本×3)` / 加载超时 / 重启预算（`maxRestarts` / `restartWindowMs`） / OOM / 非重试码；runner 以段首为毒段键（B2，`onBusy(b, b, n)`），跳过终点取两次在途终点较远者；B2b：宿主无新输入（或 L3 暂停）时不计在途 busy 的超时，splice 点欠着的 final 与 finishing 照常计时；kill 时写 `[SubDiag:finish] watchdog kill code=…` | `subtitle/live/host_watchdog.cpp`、`subtitle/service/subtitle_job_runner.cpp` |
| runner / service | Job 生命周期、宿主重启与 resume、RTF EWMA（final + partial 墙钟）、FIFO 抢占、L3 pause/restore、finish 收尾、`[SubDiag:*]` 诊断行 | `subtitle/service/subtitle_job_runner.cpp`、`subtitle_service.cpp`、`subtitle/host/asr_host_client.cpp` |
| SRT 产出 | `.srt.part` 定期刷写（`writeConfirmedToPart` 产品中恒 false）、`finalize` 写 `.srt`（永不含临时 cue）、`.subrec.json` sidecar（含毒段条目）、原子写 | `subtitle_merger.cpp`、`subtitle/core/subtitle_writers.cpp` |
| 配置默认值 | `asr/partialIntervalMs`=600、`asr/agreementN`=3、`asr/confirmGuardMs`=300（`subtitle_service.cpp:235-238`） | `subtitle_service.cpp` |

不在冻结范围：UI（QML、AutoTest 新 UI）、录制主链路、模型管理、refine（录后补识别角色）、打包与 CI。它们照常按各自规则修改，但不得改变上表的行为。M0 冻结头文件（`work-packages.md` §4）的规则继续有效，与本声明叠加。

### 1.2 方案 C 开发期间的规则

1. **不破坏伪流式路径。** 方案 C（流式通道）只能**新增**分支或旁路，不能改变 1.1 表中的行为。`load` 不带 `stream`、`asr/streamModelId` 为空时，宿主与主进程的行为必须与 `89902bd` 逐条一致（v3 T16/T23 验收同此）。
2. **回退目标就是本基线。** 流式模型缺失或许可未接受、语言不是 zh、宿主不支持、流式通道故障、L1 及以上、OOM 等场景，回退到的都是本冻结路径（O14 a.2）。所以冻结路径本身不能因流式开发而退化。
3. **不调参数、不改判定。** 冻结期间不改 1.1 表中的阈值与判定（partial 间隔、R1 预算、agreementN、confirmGuardMs、降级阈值、看门狗超时、毒段规则、rec 证据门槛）。O14 b-3（RTF 口径）等"会改变降级行为"的修改按 1.3 走审批。
4. **允许的改动**（仍需第 2 节回归清单全绿）：
   - 只为流式通道增加的分支。例如 host `applyCommands` 中按"流式启用"分流 `setLevel.partialIntervalMs`（O14 a.1），前提是流式未启用时行为不变。
   - 新增诊断字段或日志行。不删、不改现有 `[SubDiag:*]` 行的格式，AutoTest 与 PC3 判读依赖这些行。
   - 新增测试。不改、不删第 2 节清单里的测试与断言。
5. **冻结头文件**：仍按 `work-packages.md` §4 与 v3 D3/G2（A1–A9）处理，只能追加，不能修改。本声明不放宽这条规则。
6. 每个触及 1.1 表中文件的提交，提交说明或评审单都要写明"伪流式回归清单全绿"，并附 ctest 结果（命令见第 5 节）。

### 1.3 解冻与变更审批

- 对 1.1 表中行为的任何修改（包括 bug 修复、参数调整、删除 partial / LocalAgreement / R1），都必须**事先得到用户书面批准**。批准内容要写明：改哪个行为、为什么改、影响哪些清单项、有没有新增或调整的测试。
- 合入前必须满足：第 2 节回归清单**全部通过**（第 3 节的已知环境类失败除外，且失败名单与第 3 节逐项一致），全量 ctest **零新增失败**。如果有清单项的预期本身要变，就把它列进批准内容，批准后才能改测试。
- 解冻（删除老路径）另需满足 O14 c.1 的 P1–P6 前提，并按 v3 G3（D10）决定。在那之前，伪流式路径一直作为回退保留。
- 按 v3 D6 止损规则，流式主线停止时，本路径继续作为**唯一**实时字幕路径，冻结照旧有效。

## 2. 伪流式回归清单

- 名称逐字取自 `89902bd` 构建目录 `ctest -N`（共 315 项）。状态取自 T02 在 `89902bd` 上的全量 ctest（`ctest --output-on-failure -j4 --timeout 300`，315 项中 307 项通过）和 B1/B2/B2b 专项 `-V` 运行（7/7 通过）。
- 本节共 **187 项**，在 `89902bd` 上**全部通过**。任何一项失败，都算伪流式回归。
- 不依赖 ASR 模型，也不依赖真实采集，CI（Linux/Windows）可跑。第 3 节的环境类失败项不在本清单内。

### 2.1 B1 / B2 / B2b（T01 合入的修复，7 项）

其中 6 项是这三个提交新增的测试。`subtitle_d_service_poison_segment` 是原有用例，B2 改了毒段键，所以用它做 final 阶段的回归对照，一并列入。

| ctest 名称 | 来源 | 覆盖的能力 / 风险 | 89902bd |
|---|---|---|---|
| `live_partial_error_drops_partial_only` | B1 新增（`tests/asr_host/test_host_live.cpp`） | partial 识别失败不发 error、不中止 Job，final/done 照常，失败不占 seq（O14 b-1） | 通过（5.07 s） |
| `subtitle_d_service_poison_partial_segment` | B2 新增（`tests/subtitle_service/service_tests.cpp`） | partial 阶段同一段首崩溃两次：第 2 次判毒段、611 只发 1 次，跳到两次在途终点较远者，不进 L3（O14 b-2） | 通过（0.41 s） |
| `subtitle_d_service_poison_final_interval` | B2 新增 | final 阶段同一 `[b,e)` 崩溃两次，判定时机、毒段区间、611 次数和 B2 之前一致 | 通过（0.21 s） |
| `subtitle_d_service_poison_segment` | 原有，B2 回归对照 | 原有毒段跳过与 SRT 校验不变 | 通过（0.21 s） |
| `subtitle_d_service_partial_drop_stall_no_timeout` | B2b 新增 | partial 全部丢弃后停止送音频（段未封口），不误判 707、不重启；恢复后同一宿主完成 | 通过（4.82 s） |
| `subtitle_d_service_partial_hang_timeout` | B2b 新增 | 宿主真卡在 partial 里、音频继续进来时，仍判 707 并重启 1 次 | 通过（0.92 s） |
| `subtitle_d_service_splice_final_hang_timeout` | B2b 新增（反向用例） | 暂停发 splice、宿主卡在 splice 点的 final 上，没有新音频也照样判 707，防止把"无新音频"一律当空闲 | 通过（1.47 s） |

### 2.2 宿主 subrec-asr：partial/final 流程、SSM、故障注入（`tests/asr_host`，42 项）

| ctest 名称 | 覆盖的能力 / 风险 | 89902bd |
|---|---|---|
| `live_endpoint_final_and_done` | VAD 端点出 final，finish 后发 done | 通过 |
| `live_partial_stream_and_seq` | 段内 partial 连续发出，seq 从 0 递增 | 通过 |
| `live_splice_forces_cut` | splice 强制在该点封口 | 通过 |
| `live_max_segment_force_cut` | `maxSegmentMs` 强切 | 通过 |
| `live_resume_from_16k` | 重启后从 resume 点继续 | 通过 |
| `live_resume_continues_seg_ids` | 重启后段号连续 | 通过 |
| `fault_injection_counts_per_open` | fake 故障注入按每次 open 的本地段号计数，重启后注入命中同一段音频（service 毒段用例依赖） | 通过 |
| `live_finish_feeds_all_committed_before_sealing` | finish 前把已提交音频全部送入再封口 | 通过 |
| `live_restart_boundary_matches_no_restart` | 重启前后切分边界与不重启一致 | 通过 |
| `live_progress_decode_ms_includes_partials` | progress 的 decodeMs 计入 partial | 通过 |
| `live_quiet_progress_advances_done` | 静音期 quiet-watermark progress 推进 done | 通过 |
| `live_quiet_progress_never_passes_segment_begin` | quiet progress 不越过未封口段的段首 | 通过 |
| `live_set_level_disables_partial` | `setLevel.partialIntervalMs=0` 关闭 partial（L1 及以上） | 通过 |
| `live_garbage_stdout_keeps_protocol_clean` | 引擎杂散输出不污染协议通道 | 通过 |
| `ssm_budget_first_partial` | R1 预算：段首个 partial 不受预算限制 | 通过 |
| `ssm_budget_defers` | R1 预算超 25% 时推迟 partial，不重排计时，final 不受预算影响 | 通过 |
| `ssm_budget_resets_on_new_segment` | 新段重置预算 | 通过 |
| `ssm_budget_interval_zero` | `setPartialIntervalMs(0)` 时完全不出 partial，恢复后照常发出 | 通过 |
| `fault_crash_at_seg` | 识别指定段时崩溃 | 通过 |
| `fault_oom_at_seg` | 指定段 OOM 退出码 | 通过 |
| `fault_illegal_instr_exit` | 非法指令退出码 | 通过 |
| `fault_hang_at_seg_keeps_hb` | 解码卡死时心跳线程仍发 hb（只能靠段超时发现） | 通过 |
| `fault_hang_all_stops_hb` | 整体卡死时 hb 停止 | 通过 |
| `fault_load_fail_error_and_stay_alive` | 加载失败报错后宿主存活 | 通过 |
| `host_unknown_type_ignored` | 未知命令类型忽略 | 通过 |
| `host_bad_json_exits_703` | 非法 JSON 以 703 退出 | 通过 |
| `host_too_long_line_exits_703` | 超长行以 703 退出 | 通过 |
| `host_hello_version_mismatch_exits_704` | 协议版本不符以 704 退出 | 通过 |
| `host_open_before_load_not_ready` | 不 load 直接 open 返回 error NotReady(107) | 通过 |
| `host_eof_exits_zero` | stdin EOF 正常退出 | 通过 |
| `engine_final_text_and_words` | fake 引擎 final 文本与词时间 | 通过 |
| `engine_partial_prefix_grows` | fake partial 前缀随音频增长（LocalAgreement 的输入前提） | 通过 |
| `engine_partial_noise` | fake `partialNoise` | 通过 |
| `engine_partial_regress` | fake `partialRegress`（partial 回退） | 通过 |
| `engine_final_differs` | fake `finalDiffers`（final 与 partial 不同） | 通过 |
| `sherpa_missing_model_files` | SenseVoice 引擎：模型文件缺失时报错（不需要模型） | 通过 |
| `sherpa_model_resolution` | SenseVoice 模型路径解析 | 通过 |
| `sherpa_missing_vad_model` | Silero VAD 模型缺失时报错 | 通过 |
| `sherpa_invalid_config` | 非法配置拒绝 | 通过 |
| `sherpa_config_mapping` | 配置到 sherpa 参数的映射 | 通过 |
| `sherpa_result_timestamps` | 识别结果时间戳换算 | 通过 |
| `sherpa_unloaded_engine` | 未加载时 partial/final 识别都返回 `EngineNotLoaded` | 通过 |

### 2.3 IPC 协议编解码（`tests/asr_host` 协议用例，13 项）

覆盖 `PartialMsg` / `Busy` / `SetLevel` / `final` / `progress` 等消息的字段与容错（`ipc-protocol.md`）。方案 C 只能追加字段，所以这组用例必须一直保持通过。

| ctest 名称 | 覆盖的能力 / 风险 | 89902bd |
|---|---|---|
| `proto_roundtrip_all_messages` | 全部消息往返编解码 | 通过 |
| `proto_roundtrip_load_engine_request` | load 携带的引擎请求往返 | 通过 |
| `proto_roundtrip_partial_tokens` | partial 的 tokens 往返 | 通过 |
| `proto_roundtrip_final_words_prob` | final 的词与概率往返 | 通过 |
| `proto_decode_line_too_long` | 超长行拒绝 | 通过 |
| `proto_decode_not_json` | 非 JSON 拒绝 | 通过 |
| `proto_decode_unknown_type` | 未知类型的处理 | 通过 |
| `proto_decode_missing_required_fields` | 缺必填字段拒绝 | 通过 |
| `proto_decode_bad_field_types` | 字段类型错误拒绝 | 通过 |
| `proto_decode_optional_defaults` | 可选字段默认值 | 通过 |
| `proto_decode_unknown_fields_ignored` | 未知字段忽略（追加字段的兼容前提） | 通过 |
| `proto_decode_unicode_escapes` | Unicode 转义 | 通过 |
| `proto_accepted_by_role` | 按角色（live/refine）接受的消息集合 | 通过 |

### 2.4 LocalAgreement、SubtitleDocument、SentenceFixer、显示（`tests/subtitle_live` H 包，30 项）

| ctest 名称 | 覆盖的能力 / 风险 | 89902bd |
|---|---|---|
| `subtitle_h_agreement_timing` | 确认时机 | 通过 |
| `subtitle_h_agreement_guard` | `confirmGuardMs` 尾部保护 | 通过 |
| `subtitle_h_agreement_punctuation` | 标点处的确认规则 | 通过 |
| `subtitle_h_agreement_regression` | partial 回退时不撤回已确认前缀 | 通过 |
| `subtitle_h_agreement_resets` | 重置（换段 / 重启） | 通过 |
| `subtitle_h_agreement_freeze` | L1 冻结确认 | 通过 |
| `subtitle_h_agreement_mismatch` | partial 与 final 的差异字符统计（L-Q1） | 通过 |
| `subtitle_h_agreement_compatibility` | n=2/3 确认与 tentative 计算的兼容行为 | 通过 |
| `subtitle_h_agreement_plan_b` | plan B（首单元 n=2，其余 n=3） | 通过 |
| `subtitle_h_agreement_plan_b_config` | plan B 的配置注入 | 通过 |
| `subtitle_h_document_idempotent` | final 重复到达幂等 | 通过 |
| `subtitle_h_document_out_of_order` | final 乱序到达 | 通过 |
| `subtitle_h_document_resume` | resume 点计算 | 通过 |
| `subtitle_h_document_throttling` | `.srt.part` 刷写节流（`partFlushIntervalMs`） | 通过 |
| `subtitle_h_document_provisional_on` | `writeConfirmedToPart` 开启时的临时 cue | 通过 |
| `subtitle_h_document_provisional_drop` | 临时 cue 丢弃 | 通过 |
| `subtitle_h_document_provisional_off` | 关闭时不写临时 cue（产品默认） | 通过 |
| `subtitle_h_document_boundaries` | 硬边界（splice） | 通过 |
| `subtitle_h_document_states` | 句子状态迁移 | 通过 |
| `subtitle_h_document_live_config` | `setLiveConfig` 重建 agreement（agreementN / confirmGuardMs） | 通过 |
| `subtitle_h_document_refined_files` | refined 结果写回 `.srt` | 通过 |
| `subtitle_h_fixer_window` | SentenceFixer 可修订窗口 | 通过 |
| `subtitle_h_fixer_merge_boundaries` | 合并不跨硬边界 | 通过 |
| `subtitle_h_fixer_finished` | 收尾时的修订 | 通过 |
| `subtitle_h_fixer_user_edited` | 用户已编辑的 cue 不被改 | 通过 |
| `subtitle_h_fixer_refined_merge` | refined 合并 | 通过 |
| `subtitle_h_flush_midwrite_failure` | `.srt.part` 写到一半失败的处理 | 通过 |
| `subtitle_h_display_l1_each_final` | R2：L1 下每个 final 都刷新显示 | 通过 |
| `subtitle_h_display_newer_display_kept` | 较新的显示句不被旧 final 覆盖 | 通过 |
| `subtitle_h_display_own_final` | 本句 final 替换显示 | 通过 |

### 2.5 DegradeController 与 rec 证据（`tests/subtitle_live` W 包、`tests/media_clock`，33 项）

c7f6484（rec 误判修复）改了 L3 的 rec 判定输入。它的 18 项新测试（`subtitle_rec_*`、`media_clock_rec_*`）在 `89902bd` 上全部通过，一并冻结。

| ctest 名称 | 覆盖的能力 / 风险 | 89902bd |
|---|---|---|
| `subtitle_w_degrade_l0_l1_lag` | L0→L1：lag 超阈 | 通过 |
| `subtitle_w_degrade_l0_l1_rtf` | L0→L1：rtf 超阈 | 通过 |
| `subtitle_w_degrade_l0_l1_cpu` | L0→L1：sysCpu 超阈 | 通过 |
| `subtitle_w_degrade_l1_l2_lag` | L1→L2：lag | 通过 |
| `subtitle_w_degrade_l1_l2_rtf` | L1→L2：rtf | 通过 |
| `subtitle_w_degrade_sustain_reset` | 持续条件中断后重新计时 | 通过 |
| `subtitle_w_degrade_l1_l0_hysteresis` | L1→L0 回升滞回（hold） | 通过 |
| `subtitle_w_degrade_l2_l1_hysteresis` | L2→L1 回升滞回 | 通过 |
| `subtitle_w_degrade_min_interval` | 两次迁移最小间隔 | 通过 |
| `subtitle_w_degrade_l2_l3_lag` | L2→L3：lag | 通过 |
| `subtitle_w_degrade_recording_health` | rec 规则（掉帧比例 + 宿主 CPU）进 L3 | 通过 |
| `subtitle_w_degrade_health_window` | rec 的 CPU 按窗口平均，不只看最后一个样本 | 通过 |
| `subtitle_w_degrade_l3_latched` | L3 锁定 | 通过 |
| `subtitle_w_degrade_force_level` | `forceLevel` | 通过 |
| `subtitle_w_degrade_timestamps` | 过期样本不重置有效计时 | 通过 |
| `subtitle_rec_replay_o8_full` | o8 slot_event 全量回放不误入 L3（c7f6484） | 通过 |
| `subtitle_rec_replay_o8_burst` | 突发 ≥4 个跳帧槽仍立即升级 | 通过 |
| `subtitle_rec_replay_cpu_gate` | 窗口平均 CPU > 0.2 门槛 | 通过 |
| `subtitle_rec_replay_unpaired_lagged` | 未配对 lagged 仍计入 | 通过 |
| `subtitle_rec_replay_unmatched` | 未匹配 early/stale 仍计入 | 通过 |
| `subtitle_rec_replay_phase_bounds` | 相位滑移配对边界 | 通过 |
| `subtitle_rec_replay_pair_rate` | 配对豁免超过额定帧 1/3 时撤销 | 通过 |
| `subtitle_rec_health_o8` | RecordingHealthWindow：o8 场景 | 通过 |
| `subtitle_rec_health_burst` | 突发 | 通过 |
| `subtitle_rec_health_cpu_gate` | CPU 门槛 | 通过 |
| `subtitle_rec_health_sustained` | 小扰动需 ≥3 次有效丢帧且分布在 ≥2 个 1 s 桶 | 通过 |
| `subtitle_rec_health_old_event` | 过期事件 | 通过 |
| `subtitle_rec_health_pairing` | early + lagged 配对视为零损失 | 通过 |
| `subtitle_rec_health_boundaries` | 窗口边界（成熟窗口 ≥240 帧） | 通过 |
| `media_clock_rec_phase_30` | 30 fps 相位滑移 | 通过 |
| `media_clock_rec_phase_ntsc` | NTSC 帧率相位滑移 | 通过 |
| `media_clock_rec_health_30` | 30 fps rec 健康 | 通过 |
| `media_clock_rec_health_ntsc` | NTSC rec 健康 | 通过 |

### 2.6 HostWatchdog（`tests/subtitle_live` W 包，13 项）

B2/B2b 没有改 `host_watchdog.cpp` 和这些断言（包括 "Both endpoints matter"），runner 只改了交给它的区间。

| ctest 名称 | 覆盖的能力 / 风险 | 89902bd |
|---|---|---|
| `subtitle_w_watchdog_heartbeat` | 心跳丢失判定 | 通过 |
| `subtitle_w_watchdog_decode_rtf` | 段超时 `max(minDecodeTimeoutMs, 样本×3)` | 通过 |
| `subtitle_w_watchdog_load_timeout` | 加载超时 | 通过 |
| `subtitle_w_watchdog_backoff` | 重启退避 | 通过 |
| `subtitle_w_watchdog_restart_window` | 重启预算窗口 | 通过 |
| `subtitle_w_watchdog_poison` | 同一 `[b,e)` 两次在途失败判毒段，终点不同不判 | 通过 |
| `subtitle_w_watchdog_poison_idle` | busy 后已 `onIdle` 再退出不算在途失败，并打断"连续两次"计数 | 通过 |
| `subtitle_w_watchdog_gpu_cpu` | GPU 后端失败转 CPU | 通过 |
| `subtitle_w_watchdog_nonretry` | 非重试退出码 | 通过 |
| `subtitle_w_watchdog_oom` | OOM 退出 | 通过 |
| `subtitle_w_watchdog_process_started` | 未启动不判超时，`onProcessStarted` 开始计时 | 通过 |
| `subtitle_w_watchdog_set_backend` | 后端设置 | 通过 |
| `subtitle_w_watchdog_reset_for_job` | 换 Job 清空失败记录 | 通过 |

### 2.7 AsrHostClient（`tests/subtitle_host` D 包，10 项）

| ctest 名称 | 覆盖的能力 / 风险 | 89902bd |
|---|---|---|
| `subtitle_d_host_version_mismatch` | 协议版本不符 | 通过 |
| `subtitle_d_host_overlong_line` | 宿主输出超长行 | 通过 |
| `subtitle_d_host_non_json` | 宿主输出非 JSON | 通过 |
| `subtitle_d_host_unknown_type` | 未知消息类型 | 通过 |
| `subtitle_d_host_crash_restart_plan` | 崩溃后的重启计划 | 通过 |
| `subtitle_d_host_exit_classification` | 退出码分类（崩溃 / OOM / 非法指令 / 协议错） | 通过 |
| `subtitle_d_host_quit_kill_hang` | quit 无响应时 kill | 通过 |
| `subtitle_d_host_hooks_enabled` | 测试钩子开启 | 通过 |
| `subtitle_d_host_hooks_disabled` | 测试钩子关闭（生产路径读不到 fake 钩子） | 通过 |
| `subtitle_d_host_commands_append` | append 等命令下发 | 通过 |

### 2.8 SubtitleService / SubtitleJobRunner 服务级（`tests/subtitle_service` D 包，29 项，另 6 项见 2.1）

`tap_*` 8 项只有在 `SUBREC_TAP_HAS_FFMPEG` 时才登记。T02 构建里这 8 项都已登记且通过。

| ctest 名称 | 覆盖的能力 / 风险 | 89902bd |
|---|---|---|
| `subtitle_d_service_realtime_finalize` | 实时出字并在 finish 后生成 `.srt` | 通过 |
| `subtitle_d_service_rtf_l1` | rtf 高时降 L1（只出 final） | 通过 |
| `subtitle_d_service_rtf_l2` | 降 L2 | 通过 |
| `subtitle_d_service_crash_recovery` | 宿主崩溃后重启并 resume | 通过 |
| `subtitle_d_service_hang_recovery` | 宿主卡死判 707 后重启 | 通过 |
| `subtitle_d_service_oom_l1_l3` | 第 1 次 OOM 降 L1，第 2 次 L3 | 通过 |
| `subtitle_d_service_illegal_instruction` | 非法指令（CPU 不支持）不重试 | 通过 |
| `subtitle_d_service_protocol_exit_191` | 协议错误退出码 | 通过 |
| `subtitle_d_service_end_false` | `finishJob(..., false)` 不定稿，只留 `.srt.part` | 通过 |
| `subtitle_d_service_shutdown_incomplete` | 未完成时 shutdown 写 incomplete sidecar | 通过 |
| `subtitle_d_service_current_split` | 当前句实色 / 浅色两段（confirmed / tentative） | 通过 |
| `subtitle_d_service_live_config` | 录制中改 LiveConfig | 通过 |
| `subtitle_d_service_restore_live` | 退出 L3 后 `restoreLive` | 通过 |
| `subtitle_d_service_fifo_preemption` | 多 Job FIFO 与抢占 | 通过 |
| `subtitle_d_service_service_end_false` | Service 层 endRecording(false) | 通过 |
| `subtitle_d_service_service_shutdown` | Service shutdown | 通过 |
| `subtitle_d_service_service_throttle` | Service 节流 | 通过 |
| `subtitle_d_service_service_health_l3` | 录制健康触发 L3 | 通过 |
| `subtitle_d_service_service_engine_request_provider` | 引擎请求 provider（live 资源限制与 after 模式） | 通过 |
| `subtitle_d_service_rec_startup_baseline` | rec 基线在采集开始后建立（O2） | 通过 |
| `subtitle_d_service_rec_evidence` | c7f6484：相位滑移配对不进 L3，突发进 L3 | 通过 |
| `subtitle_d_service_tap_realtime` | 经 AudioTap 的实时出字 | 通过 |
| `subtitle_d_service_tap_rtf_l1` | 经 Tap：降 L1 | 通过 |
| `subtitle_d_service_tap_rtf_l2` | 经 Tap：降 L2 | 通过 |
| `subtitle_d_service_tap_crash` | 经 Tap：崩溃恢复 | 通过 |
| `subtitle_d_service_tap_hang` | 经 Tap：卡死恢复 | 通过 |
| `subtitle_d_service_tap_poison` | 经 Tap：毒段跳过 | 通过 |
| `subtitle_d_service_tap_oom` | 经 Tap：OOM | 通过 |
| `subtitle_d_service_tap_illegal` | 经 Tap：非法指令 | 通过 |

### 2.9 SRT 产出与音频 spool（`tests/subtitle_core`、`tests/subtitle_audio`，10 项）

| ctest 名称 | 覆盖的能力 / 风险 | 89902bd |
|---|---|---|
| `subtitle_core_golden_srt` | SRT 输出与 golden 逐字一致 | 通过 |
| `subtitle_core_srt_roundtrip` | SRT 往返 | 通过 |
| `subtitle_core_srt_invalid` | 非法 SRT 拒绝 | 通过 |
| `subtitle_core_cues_hard_boundaries` | cue 不跨硬边界（splice） | 通过 |
| `subtitle_core_atomic_success` | 原子写成功 | 通过 |
| `subtitle_core_atomic_midwrite_failure` | 原子写中途失败不留半文件 | 通过 |
| `subtitle_audio_spool_roundtrip` | PCM spool 读写往返（宿主 SpoolTailReader 的输入） | 通过 |
| `subtitle_audio_publish_monotonic` | committed 水位单调发布 | 通过 |
| `subtitle_audio_idle_splice` | 空闲时 splice | 通过 |
| `subtitle_audio_worker_publish_splice` | IngestWorker 发布 splice | 通过 |

## 3. 已知环境类失败（不计入回归判定）

T02 在 `89902bd` 上跑全量 ctest：315 项中 307 项通过，8 项失败。这 8 项的名单与 T14 在同一 `89902bd` 上的基线失败名单（`T14-build/baseline.failed.txt`）**逐项一致**，全部属于环境原因，与伪流式路径无关，**零新增失败**。

| 顶层 ctest 名称 | ctest 标签 | 失败原因（取自 T02 全量日志） | 类别 |
|---|---|---|---|
| `sherpa_growing_wav_keywords_rtf` | device needs_asr_model | `test_sherpa_model.cpp:35: needs_asr_model: set SUBREC_ASR_MODEL_DIR to a local test fixture` | 缺 ASR 模型（PC3 才跑） |
| `sherpa_vad_stream_boundaries` | device needs_asr_model | `test_sherpa_model.cpp:35: needs_asr_model: set SUBREC_ASR_TEST_WAV to a local test fixture` | 缺 ASR 模型 / 测试音频 |
| `record_seconds_subtitle_live` | device needs_asr_model subtitle | 启动 `appSubRec` 跑 AutoTest 真实录制场景（`tests/subtitle_pipeline/CMakeLists.txt` 注释"Registered for PC3 only"），沙箱里没有采集设备和模型，0.05 s 即失败 | 需真实设备 + 模型 |
| `subtitle_pipeline_cue_timing_splices` | G ci pipeline subtitle | `avcodec_find_encoder(AV_CODEC_ID_AAC)` 返回 FALSE（"AAC encoder is required"） | 本机 FFmpeg 缺 AAC 编码器 |
| `subtitle_pipeline_pause_final_latency` | G ci pipeline subtitle | 同上 | 本机 FFmpeg 缺 AAC 编码器 |
| `subtitle_pipeline_hung_host_throughput` | G ci pipeline subtitle | 同上 | 本机 FFmpeg 缺 AAC 编码器 |
| `subtitle_pipeline_tap_exit_paths` | G ci pipeline subtitle | 同上 | 本机 FFmpeg 缺 AAC 编码器 |
| `subrec_ui` | ui | 内嵌 ctest 43 项中 4 项失败（见下表），整体记为失败 | UI 沙箱（缺 Qt SVG 图像插件） |

`subrec_ui` 内嵌的 4 项失败（它们不是顶层 ctest 名称，`ctest -N` 里查不到，只在 `subrec_ui` 的输出里出现）：

| 内嵌用例 | 失败点 | 原因 |
|---|---|---|
| subtitle_view_tests | `subtitle_view_tests.cpp(98)`：`warnings.count()` 24 ≠ 0 | QML `Error decoding: …svg: Unsupported image format`（沙箱 Qt 缺 SVG 图像插件） |
| theme_controller_tests | "§2.8 icon present and rasterisable" 多个图标失败 | 同上，SVG 图标无法栅格化 |
| ui_controls_tests | `ui_controls_tests.cpp(483)`：`image status` 3 ≠ 1 | 同上 |
| subtitle_live_ui_tests | `subtitle_live_ui_tests.cpp(306)` 等：`warnings.count()` ≠ 0 | 同上，SVG 告警被计数 |

判定规则：
- 回归判定只看第 2 节。第 3 节的项目在本机环境下失败不算回归。
- 第 3 节以外如果出现任何新的失败，或者第 3 节某项的**失败原因变了**（比如 pipeline 用例不再是 AAC 编码器，而是断言失败），都算新增失败，要按回归处理。
- 在 PC3 或带 AAC 编码器与模型的环境里，`subtitle_pipeline_*` 与 `sherpa_*`、`record_seconds_subtitle_live` 应该通过，届时一并纳入回归判定。

## 4. T01 合并评审结论（T02）

结论：**没有语义回归，没有漏合，后续提交也没有覆盖或冲突。** 集成分支上的 B1/B2/B2b 三个提交，与 O16 原始提交逐字节相同（`git show` 输出只差首行 commit hash，作者、日期、说明、diff 全同），属于无冲突的 cherry-pick，hash 变化只因为父提交不同。

| 项 | 集成分支提交 | O16 原始提交 | 关键文件 | 与原始的差异 | 后续提交的影响 | 结论 |
|---|---|---|---|---|---|---|
| B1：partial 识别失败只丢弃该次 partial，不丢段，host 不退出 | `1905639` | `3c45bf7` | `tools/asr_host/src/host_runtime.cpp`、`engine_fake.cpp`、`tests/asr_host/{test_host_live.cpp,host_driver.h,CMakeLists.txt}` | 无（5 文件 +104/−13，逐字节一致） | c7f6484、89902bd 没有改这些文件 | 等价，通过 |
| B2：毒段以段首为键，partial 崩溃可检出 | `d272acb` | `4ceb591` | `subtitle/service/subtitle_job_runner.cpp`（busy 回调 `onBusy(b, b, n)`；exited 回调 `failedBusyEnd`、`skipTo = max(...)`）、`tests/subtitle_service/{service_tests.cpp,CMakeLists.txt}` | 无（3 文件 +67/−3） | c7f6484 改了同一 runner 文件，但只改 include、`Job` 新增 `recordingWindow`、`tick()` 中降级 / rec 判定段、新增 `onHealthSample` 重载，与 busy/exited 回调不重叠；测试侧只新增 `rec_evidence` 用例（`list(APPEND cases rec_evidence)`），不改 B2 的用例 | 等价，通过 |
| B2b（暂停误重启）：partial 被丢弃后空闲宿主不再误判 707；watchdog kill 日志含 `code=` | `71a055a` | `67607f6` | `subtitle_job_runner.cpp`（`inFlight`/`busySamples`、`waitsForInput()`、`tick()` 中重拨 `onBusy`、`watchdog kill code=` 日志）、测试同上 | 无（3 文件 +95/−4） | c7f6484 的 rec 判定改变的是**何时**进 L3；`waitsForInput()` 只读 `degrade.level()==L3Deferred`，进入 L3 仍然经过 `level()` → `pauseJob`，语义不受影响 | 等价，通过 |

核对方式：
- `diff o16-orig/<原始>.patch t01-merged/<集成>.patch`：三对都只有第 1 行不同。
- 在 `89902bd` 工作树里逐处核对最终代码：`host_runtime.cpp:539-548`（B1 分支）、`engine_fake.cpp:179-185,277,338-339`（钩子）、`subtitle_job_runner.cpp:98-100,162-167,235,263-281,316-326,379-388`（B2/B2b），都与 O16 报告描述一致。
- `git log c79f565..89902bd -- <B 线 8 个文件>`：只有 1905639、d272acb、71a055a、c7f6484 四个提交，89902bd 没有碰这些文件。
- 测试：2.1 节 7 项在 `89902bd` 上 7/7 通过（`-V` 专项运行），全量运行中同样通过；全量零新增失败（第 3 节）。

需要注意的细节（不影响结论）：
1. T02 单据里说的"7 个新增测试"，实际是 6 个新增测试加 1 个原有对照用例 `subtitle_d_service_poison_segment`。B1 新增 1 个，B2 新增 2 个，B2b 新增 3 个。
2. O14 b-5 引用的行号 `host_runtime.cpp:519`，在 B1 之后变成了 `:521`（见第 6 节）。
3. O16 遗留问题仍然有效，冻结期间不处理：B2b 遗留 1（无输入时真卡死要等输入恢复后才判 707）、遗留 2（四条件同时出现的窄边界，仍可能误判一次 707）、遗留 3（L3 暂停期间不计时这条分支没有单测）；B2 遗留 2、3（跳过终点取较远者；毒段键只看段首）；B1 遗留 3、4（partial 连续失败不节流；失败的 partial 不计 decodeMs）。这些都需要 PC3 实测（O16 §3.6、§4.6、§5.7）。
4. c7f6484 改了冻结头文件 `degrade_controller.h`、`subtitle_job_runner.h`、`subtitle_service.h`（都是追加）。是否已经按 M0 流程获得同意，由 v3 T03 / G2 核查。本冻结**以 `89902bd` 的现状为基线**，不代表对这项流程问题已经下了结论。

## 5. 如何运行回归清单

构建参数与 T14/T02 相同（`-DSUBREC_BUILD_SUBTITLE=ON -DSUBREC_SUBTITLE_WITH_QT=ON -DSUBREC_ASR_BUILD_TESTS=ON -DSUBREC_STRIP_TEST_HOOKS=OFF` 等）。B1/B2b 的用例依赖测试钩子，所以 `SUBREC_STRIP_TEST_HOOKS` 必须为 OFF。下面以 `BLD` 表示构建目录。正则都用 `^…$` 锚定，并且已经对照 `ctest -N` 的 315 个名称校验过：`RB` 恰好选中 7 项，`RA` 恰好选中第 2 节的 187 项，`ENV` 恰好选中第 3 节的 8 项。

```sh
# 1) B1/B2/B2b 七项（2.1 节）
RB='^(live_partial_error_drops_partial_only|subtitle_d_service_(poison_segment|poison_final_interval|poison_partial_segment|partial_drop_stall_no_timeout|partial_hang_timeout|splice_final_hang_timeout))$'
ctest --test-dir "$BLD" --output-on-failure -R "$RB"

# 2) 伪流式回归清单全部 187 项（第 2 节）
RA='^((live|fault|ssm_budget|proto|subtitle_h|subtitle_w|subtitle_rec|media_clock_rec|subtitle_d_host|subtitle_d_service)_[a-z0-9_]+|host_(unknown_type_ignored|bad_json_exits_703|too_long_line_exits_703|hello_version_mismatch_exits_704|open_before_load_not_ready|eof_exits_zero)|engine_(final_text_and_words|partial_prefix_grows|partial_noise|partial_regress|final_differs)|sherpa_(missing_model_files|model_resolution|missing_vad_model|invalid_config|config_mapping|result_timestamps|unloaded_engine)|subtitle_core_(golden_srt|srt_roundtrip|srt_invalid|cues_hard_boundaries|atomic_success|atomic_midwrite_failure)|subtitle_audio_(spool_roundtrip|publish_monotonic|idle_splice|worker_publish_splice))$'
ctest --test-dir "$BLD" -N -R "$RA" | tail -1          # 期望 "Total Tests: 187"
ctest --test-dir "$BLD" --output-on-failure -j4 --timeout 300 -R "$RA"   # 期望 100% tests passed

# 3) 全量 + 环境类失败名单比对（第 3 节）
ctest --test-dir "$BLD" --output-on-failure -j4 --timeout 300 2>&1 | tee ctest.log
grep -E '^\s+[0-9]+ - ' ctest.log | sed -E 's/^\s+[0-9]+ - ([^ ]+).*/\1/' | sort -u > failed.txt
ENV='^(subrec_ui|sherpa_growing_wav_keywords_rtf|sherpa_vad_stream_boundaries|record_seconds_subtitle_live|subtitle_pipeline_(cue_timing_splices|pause_final_latency|hung_host_throughput|tap_exit_paths))$'
# subrec_ui 会把内嵌 ctest 的失败汇总也打印出来，上面的 grep 会一并取到这 4 个内嵌名称
NESTED='^(subtitle_view_tests|theme_controller_tests|ui_controls_tests|subtitle_live_ui_tests)$'
grep -vE "$ENV" failed.txt | grep -vE "$NESTED"   # 期望无输出。有输出即新增失败
```

`failed.txt` 在 `89902bd` 上应恰好是 12 行（8 个顶层 + 4 个内嵌），与 `T14-build/baseline.failed-full.txt` 相同。名单相同还不够，还要抽查第 3 节各项的失败原因有没有变化。

分组运行（排查时用）：

| 组 | `-R` 正则 | 项数 |
|---|---|---|
| 2.2 宿主 live/fault/SSM | `'^(live\|fault\|ssm_budget)_[a-z0-9_]+$'` | 25（含 2.1 的 1 项） |
| 2.2 宿主协议容错 / 引擎 | `'^(host_(unknown_type_ignored\|bad_json_exits_703\|too_long_line_exits_703\|hello_version_mismatch_exits_704\|open_before_load_not_ready\|eof_exits_zero)\|engine_(final_text_and_words\|partial_prefix_grows\|partial_noise\|partial_regress\|final_differs)\|sherpa_(missing_model_files\|model_resolution\|missing_vad_model\|invalid_config\|config_mapping\|result_timestamps\|unloaded_engine))$'` | 18 |
| 2.3 协议 | `'^proto_[a-z0-9_]+$'` | 13 |
| 2.4 LocalAgreement / 合并 | `'^subtitle_h_[a-z0-9_]+$'` | 30 |
| 2.5 降级与 rec | `'^(subtitle_w_degrade\|subtitle_rec\|media_clock_rec)_[a-z0-9_]+$'` | 33 |
| 2.6 看门狗 | `'^subtitle_w_watchdog_[a-z0-9_]+$'` | 13 |
| 2.7 宿主客户端 | `'^subtitle_d_host_[a-z0-9_]+$'` | 10 |
| 2.8 服务级 | `'^subtitle_d_service_[a-z0-9_]+$'` | 35（含 2.1 的 6 项） |
| 2.9 SRT / spool | `'^(subtitle_core_(golden_srt\|srt_roundtrip\|srt_invalid\|cues_hard_boundaries\|atomic_success\|atomic_midwrite_failure)\|subtitle_audio_(spool_roundtrip\|publish_monotonic\|idle_splice\|worker_publish_splice))$'` | 10 |

表中的 `\|` 是 Markdown 表格转义，复制到 shell 时要写成 `|`。

## 6. 暂缓项 b-5 / b-6

出处：O14 §b.1 表第 141–142 行（`O14-freeze-pseudo-streaming-analysis.md`）。O14 标为"低"，冻结期不修；v3 T02 要求记录为暂缓。O16（B1/B2/B2b）没有处理这两项，也没有改变它们的状态。

| # | 记录内容（O14 原文） | 位置（O14 当时 @c79f565 → 现在 @89902bd） | 影响 | 暂缓原因 | 重新评估条件 |
|---|---|---|---|---|---|
| b-5 | `partialInFlight` 参数恒为 false，是死参数 | `host_runtime.cpp:519` → **`:521`**（`ssm.next(committed, nowMs(), false)`，B1 在上方插入代码后行号后移 2 行）；`segment_state_machine.cpp:159`（不变，`\!partialInFlight` 判断）；声明在 `tools/asr_host/src/host_runtime.h:85` | 无行为影响：partial 在解码线程里同步识别，调用 `next()` 时不可能有在途 partial，所以 SSM 文件头注释说的"partialInFlight 时跳过本次、不重排计时"那条分支永远走不到 | 低；删掉这个参数要改 `host_runtime.h`（`tools/asr_host/src/*.h` 属于冻结头文件），收益为零，还会带来冻结路径的改动 | ① 方案 C 或后续改动让 partial 异步执行（例如移到独立线程或独立识别器）。这时参数会变得"有意义"，必须先补测试再接线。② 采纳 O16 B1 遗留 3（"同段 partial 连续失败让 SSM 停发 partial"），需要改 SSM 时一并评估。③ 第 3 步删除 partial 或 SSM 的 partial 分支时一并清理。以上都按 1.3 审批 |
| b-6 | 临时 cue 清理不完整 | `subtitle_merger.cpp:356-359`（不变；`onHostRestarted` 只 `dropProvisional(m_agreement.state().id)`） | 只在 `writeConfirmedToPart=true` 时出现：毒段或被丢弃的段留下的临时 cue 会一直留在 `.srt.part` 里。产品里没有这个 QSettings 键，`writeConfirmedToPart` 恒为 false；`finalize` 固定不输出临时 cue，最终 `.srt` 不受影响（O14 a.3）。产品中不可达 | 低（不修）；产品不可达，修复会改 merger 冻结行为 | ① 产品开放 `writeConfirmedToPart`（新增设置项或默认改为 true）。② 方案 C 打算复用临时 cue 写 `.srt.part`（O14 a.3：草案让流式模式视为关闭，所以目前不涉及）。③ B2 毒段跳过在 PC3 上发现 `.srt.part` 有残留（只在测试开关下）。满足任一条，就按 1.3 申请修复，并补"毒段 / 重启后无残留临时 cue"的用例 |

与 O16 遗留项的关系：O16 的遗留项（第 4 节细节 3）是 B 线修复本身的边界，同样冻结期不修，需要 PC3 实测。它们和 b-5/b-6 相互独立，只有 B1 遗留 3 与 b-5 同在 SSM，如果日后要动 SSM，就合并评估。b-3（RTF 口径）、b-4（rec 规则误报）不属于本暂缓记录：b-4 已由 c7f6484 处理，b-3 按 1.2 第 3 条走审批。

## 7. T22 核对补记（2026-12-14，分支 `ai-subtitle-stream-t22`）

本文由 T22 从 `t02/ai-subtitle-stream-t02` 的 `16ae9f6` 原样 cherry-pick 合入（`git cherry-pick -x`），第 1–6 节未改；本节是 T22 追加的核对记录。

1. **187 项名单核对**：与 T22 构建树 `ctest -N` 逐个比对，187 项全部存在，**没有改名、没有缺失**。其中 180 项在主工程构建树（NEW_UI=OFF 与 ON 两棵树都有）；
   `sherpa_*` 7 项只在启用 sherpa 的构建里登记（`tests/asr_host/CMakeLists.txt` 的 `if(SUBREC_ASR_WITH_SHERPA)`），即五套测试中的
   Sherpa 独立构建（`tools/asr_host`，`-DSUBREC_ASR_WITH_SHERPA=ON`）。
2. **运行结果**：在 `f4716ee` 上（T22 改动前）180 项单独运行 180/180 通过；在 T22 最终提交上，NEW_UI=OFF 与 NEW_UI=ON 全量里这 180 项全部通过，
   Sherpa 独立构建里 7 项全部通过。即 **187/187 通过**（沙箱内运行）。
3. **第 5 节正则需要补排除**：方案 C 之后新增的流式用例与 `RA` 的前缀重叠（`proto_stream_*`、`subtitle_h_stream_*`、`subtitle_w_stream_*`、
   `subtitle_d_service_stream_*`、`subtitle_d_host_{stream_ready,features_old_host,loaded_stream_fields}`），现在 `ctest -N -R "$RA"` 在主工程树上选中 241 项。
   精确选中冻结清单要加排除正则（已在 T22 构建树上验证：主工程树恰好 180 项，与第 2 节名单逐项相同）：

   ```sh
   EX='^((proto|subtitle_h|subtitle_w|subtitle_d_service)_stream_[a-z0-9_]+|subtitle_d_host_(stream_ready|features_old_host|loaded_stream_fields))$'
   ctest --test-dir "$BLD" -N -R "$RA" -E "$EX" | tail -1      # 主工程树期望 180；sherpa 7 项在 Sherpa 独立构建中跑
   ```
4. **第 3 节环境类失败的变化**：当前环境的 FFmpeg 带 AAC 编码器，`subtitle_pipeline_*` 4 项已通过；系统 Qt 装有 SVG 图像插件（`libqsvg.so`），
   `subrec_ui` 及其内嵌 4 项已通过。NEW_UI=ON 的 UI 用例依赖该插件，缺插件时会按第 3 节的原因失败（见 `t21-stream-model.md`「测试环境依赖」）。
   仍然失败的只有 `record_seconds_subtitle_live`（需设备与模型）。沙箱禁用 unix socket 时 `single_instance` 也会失败，属环境原因。
5. **规则 1.2 第 6 条**：T22 的 `5dc8c5e` 触及第 1.1 表中的 `degrade_controller.cpp`。改动只影响 streamLag 观察期（只有流式通道启用并发生过
   streamLag 降级时才存在），`streamLagSec` 无值时与 89902bd 逐 tick 一致（`subtitle_w_stream_lag_absent_matches_legacy`）。
   伪流式回归清单 187/187 全绿，全量结果见 T22 报告 §9。
