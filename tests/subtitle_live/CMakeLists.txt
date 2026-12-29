# Package H. W can append its own executables and cases below this block.
add_executable(subtitle_h_agreement_tests h_agreement.cpp)
add_executable(subtitle_h_document_tests h_document.cpp)
add_executable(subtitle_h_fixer_tests h_fixer.cpp)
foreach(group IN ITEMS agreement document fixer)
    target_link_libraries(subtitle_h_${group}_tests PRIVATE subtitle_live)
endforeach()
set(h_agreement_cases timing guard punctuation regression resets freeze mismatch compatibility plan_b plan_b_config)
set(h_document_cases idempotent out_of_order resume throttling provisional_on provisional_drop
    provisional_off boundaries states live_config refined_files)
set(h_fixer_cases window merge_boundaries finished user_edited refined_merge)
foreach(group IN ITEMS agreement document fixer)
    foreach(case IN LISTS h_${group}_cases)
        add_test(NAME subtitle_h_${group}_${case} COMMAND subtitle_h_${group}_tests ${case})
        set_tests_properties(subtitle_h_${group}_${case} PROPERTIES TIMEOUT 30 LABELS "subtitle;live;H")
    endforeach()
endforeach()
# Reuse B's compile-time fault seam without changing its source or production target.
add_executable(subtitle_h_atomic_tests h_atomic.cpp ../../subtitle/core/subtitle_writers.cpp)
target_link_libraries(subtitle_h_atomic_tests PRIVATE subtitle_live)
target_compile_definitions(subtitle_h_atomic_tests PRIVATE SUBREC_CORE_TEST_SEAM=1)
add_test(NAME subtitle_h_flush_midwrite_failure COMMAND subtitle_h_atomic_tests)
set_tests_properties(subtitle_h_flush_midwrite_failure PROPERTIES TIMEOUT 30 LABELS "subtitle;live;H")
# O8: the live line follows every final when partials are off (L1).
add_executable(subtitle_h_display_tests h_display.cpp)
target_link_libraries(subtitle_h_display_tests PRIVATE subtitle_live)
foreach(case IN ITEMS l1_each_final newer_display_kept own_final)
    add_test(NAME subtitle_h_display_${case} COMMAND subtitle_h_display_tests ${case})
    set_tests_properties(subtitle_h_display_${case} PROPERTIES TIMEOUT 30 LABELS "subtitle;live;H")
endforeach()
# T14 (A8): SubtitleMerger::onStream stub (records only; display rules arrive with T17).
add_executable(subtitle_h_stream_tests h_stream.cpp)
target_link_libraries(subtitle_h_stream_tests PRIVATE subtitle_live)
# T17：保留 T14 桩测试函数但不再登记；显示规则、共存与文档隔离进入 ci。
foreach(case IN ITEMS revisions display_updates token_guard no_tokens_utf8 token_mismatch revision_replaces
        endpoint_retained overlap_final_takes_over old_final_no_reclaim nonoverlap_final_keeps_stream
        final_discards_draft clear_boundaries clear_levels fault_ignored isolated_from_document)
    add_test(NAME subtitle_h_stream_${case} COMMAND subtitle_h_stream_tests ${case})
    set_tests_properties(subtitle_h_stream_${case} PROPERTIES TIMEOUT 30 LABELS "subtitle;live;H")
endforeach()

if(SUBREC_BUILD_LEGACY_SUBTITLE)   # 旧管线的降级、看门狗和丢帧证据
# ---- Package W: injected timestamps and ManualClock, no sleeps or host process. ----
add_executable(subtitle_w_degrade_tests w_degrade.cpp)
add_executable(subtitle_w_watchdog_tests w_watchdog.cpp)
set(w_degrade_cases l0_l1_lag l0_l1_rtf l0_l1_cpu l1_l2_lag l1_l2_rtf sustain_reset
    l1_l0_hysteresis l2_l1_hysteresis min_interval l2_l3_lag recording_health health_window
    l3_latched force_level timestamps)
set(w_watchdog_cases heartbeat decode_rtf load_timeout backoff restart_window poison poison_idle
    gpu_cpu nonretry oom process_started set_backend reset_for_job)
foreach(group IN ITEMS degrade watchdog)
    target_link_libraries(subtitle_w_${group}_tests PRIVATE subtitle_legacy_core)
    foreach(case IN LISTS w_${group}_cases)
        add_test(NAME subtitle_w_${group}_${case} COMMAND subtitle_w_${group}_tests ${case})
        set_tests_properties(subtitle_w_${group}_${case} PROPERTIES TIMEOUT 10 LABELS "subtitle;live;W")
    endforeach()
endforeach()
# T14 (A5/A6): streamLag in both tick entries; legacy/ holds the 89902bd controller for parity.
add_executable(subtitle_w_stream_lag_tests w_stream_lag.cpp
    legacy/degrade_controller_89902bd.h legacy/degrade_controller_89902bd.cpp)
target_link_libraries(subtitle_w_stream_lag_tests PRIVATE subtitle_legacy_core)
foreach(case IN ITEMS absent_matches_legacy threshold_hold no_value_resets priority min_interval
        l0_only rec_precedes entries_equivalent)
    add_test(NAME subtitle_w_stream_lag_${case} COMMAND subtitle_w_stream_lag_tests ${case})
    set_tests_properties(subtitle_w_stream_lag_${case} PROPERTIES TIMEOUT 10 LABELS "subtitle;live;W")
endforeach()
# T20 (W): streamLag hysteresis (120 s recovery, 30 s probation with 5 s hold, L1 lock at count >= 2).
add_executable(subtitle_w_stream_hysteresis_tests w_stream_hysteresis.cpp)
target_link_libraries(subtitle_w_stream_hysteresis_tests PRIVATE subtitle_legacy_core)
foreach(case IN ITEMS first_degrade recover_needs_120s probation_5s probation_expires
        second_degrade_locks_l1 other_reason_not_counted nullopt_no_timing
        force_level_keeps_count instances_isolated oscillation_10min runner_echo_keeps_probation)
    add_test(NAME subtitle_w_stream_hysteresis_${case} COMMAND subtitle_w_stream_hysteresis_tests ${case})
    set_tests_properties(subtitle_w_stream_hysteresis_${case} PROPERTIES TIMEOUT 10 LABELS "subtitle;live;W")
endforeach()

add_executable(subtitle_rec_health_tests w_rec_health.cpp)
add_executable(subtitle_rec_replay_tests w_rec_replay.cpp)
target_link_libraries(subtitle_rec_replay_tests PRIVATE subtitle_legacy_core)
foreach(case IN ITEMS o8_full o8_burst cpu_gate unpaired_lagged unmatched phase_bounds pair_rate
        pc3_t24_b1 pc3_t24_multi lagged_only bidirectional_pair stale_not_forgiven multi_slot_no_pair)
    add_test(NAME subtitle_rec_replay_${case} COMMAND subtitle_rec_replay_tests ${case})
    set_tests_properties(subtitle_rec_replay_${case} PROPERTIES TIMEOUT 10 LABELS "ci;subtitle;live;rec")
endforeach()
target_link_libraries(subtitle_rec_health_tests PRIVATE subtitle_legacy_core)
foreach(case IN ITEMS o8 burst cpu_gate sustained old_event pairing boundaries)
    add_test(NAME subtitle_rec_health_${case} COMMAND subtitle_rec_health_tests ${case})
    set_tests_properties(subtitle_rec_health_${case} PROPERTIES TIMEOUT 10 LABELS "ci;subtitle;live;rec")
endforeach()

# The application includes tests/media_clock only on Windows. Register this
# portable scheduler integration here so Linux ci also runs it, while standalone
# subtitle builds keep their existing Qt-free/FFmpeg-free dependency boundary.
if(TARGET queue_module)
    add_executable(media_clock_rec_phase_tests ../media_clock/rec_phase_tests.cpp ../../queue/video_tick_scheduler.cpp)
    target_include_directories(media_clock_rec_phase_tests PRIVATE ../.. "${FFMPEG_INCLUDE_DIR}")
    target_link_libraries(media_clock_rec_phase_tests PRIVATE subtitle_legacy_core "${AVUTIL_LIB}")
    foreach(rate IN ITEMS 30 ntsc beat)
        add_test(NAME media_clock_rec_phase_${rate} COMMAND media_clock_rec_phase_tests ${rate})
        set_tests_properties(media_clock_rec_phase_${rate} PROPERTIES TIMEOUT 10 LABELS "ci;clock;rec")
    endforeach()
    add_executable(media_clock_rec_health_tests ../media_clock/rec_health_tests.cpp ../../queue/video_tick_scheduler.cpp)
    target_include_directories(media_clock_rec_health_tests PRIVATE ../.. "${FFMPEG_INCLUDE_DIR}")
    target_link_libraries(media_clock_rec_health_tests PRIVATE subtitle_legacy_core "${AVUTIL_LIB}")
    foreach(rate IN ITEMS 30 ntsc)
        add_test(NAME media_clock_rec_health_${rate} COMMAND media_clock_rec_health_tests ${rate})
        set_tests_properties(media_clock_rec_health_${rate} PROPERTIES TIMEOUT 10 LABELS "ci;clock;rec")
    endforeach()
endif()
endif()   # SUBREC_BUILD_LEGACY_SUBTITLE

include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/SubRecTests.cmake")
subrec_configure_tests()
