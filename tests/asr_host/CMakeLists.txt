# tests/asr_host（工作包 C）。两种进入方式：
#   1) 独立：cmake -S tools/asr_host -B build-asr（SUBREC_ASR_BUILD_TESTS 默认 ON）
#   2) 仓库内：顶层 -DSUBREC_BUILD_SUBTITLE=ON 且测试开关开启时自动构建（tools/asr_host 缺省跟随
#      SUBREC_BUILD_LIFECYCLE_TESTS / BUILD_TESTING），本目录末尾按 SubRecTests 规则登记：
#      ci 标签 + 目标进 SUBREC_TEST_TARGETS（顶层 WIN32 块汇成 subrec_tests 依赖）。
# 纯 C++17 测试框架（无外部依赖）；崩溃/挂起类用例逐个设 TIMEOUT，ctest 不会卡死。

if(SUBREC_BUILD_LEGACY_SUBTITLE)   # 旧管线的独立识别程序
add_executable(asr_host_tests
    test_framework.h
    test_main.cpp
    child_process.h
    child_process.cpp
    wav_builder.h
    host_driver.h
    test_paths.h
    "${SUBREC_ASR_REPO_ROOT}/tools/asr_host/legacy/fake_host/fake_host_script.cpp"
    test_protocol.cpp
    test_protocol_stream.cpp
    legacy/asr_protocol_89902bd.h
    legacy/asr_protocol_89902bd.cpp
    test_options.cpp
    test_fake_engine.cpp
    test_stream.cpp
    test_fake_host.cpp
    test_host_live.cpp
    test_host_stream.cpp
    test_segment_budget.cpp
    test_utf8_paths.cpp
)
target_include_directories(asr_host_tests PRIVATE
    "${SUBREC_ASR_REPO_ROOT}"
    "${SUBREC_ASR_REPO_ROOT}/tools/asr_host/legacy"
    "${SUBREC_ASR_REPO_ROOT}/tools/asr_host/src")
target_link_libraries(asr_host_tests PRIVATE subrec_asr_core)
add_executable(asr_stream_test_child stream_test_child.cpp)
target_link_libraries(asr_stream_test_child PRIVATE subrec_asr_core)
add_dependencies(asr_host_tests asr_stream_test_child)

# T16 基线运行时快照（625eb7e）；仅用于无 stream 的进程级差分验证。
add_executable(asr_host_baseline
    legacy/host_runtime_625eb7e.cpp
    "${SUBREC_ASR_REPO_ROOT}/tools/asr_host/legacy/main.cpp")
target_link_libraries(asr_host_baseline PRIVATE subrec_asr_core)
if(WIN32 AND NOT MSVC AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_link_options(asr_host_baseline PRIVATE -municode)
endif()
add_dependencies(asr_host_tests asr_host_baseline)

target_compile_definitions(asr_host_tests PRIVATE
    SUBREC_ASR_BASELINE_EXE="$<TARGET_FILE:asr_host_baseline>"
    SUBREC_ASR_STREAM_CHILD="$<TARGET_FILE:asr_stream_test_child>"
    SUBREC_ASR_TEST_EXE="$<TARGET_FILE:asr_host_tests>"
    SUBREC_ASR_EXE="$<TARGET_FILE:subrec-asr>"
    SUBREC_ASR_FAKEHOST_EXE="$<TARGET_FILE:subrec-asr-fakehost>")
add_dependencies(asr_host_tests subrec-asr subrec-asr-fakehost)

# 每个用例一个 ctest 条目（超时：崩溃/挂起类必须设置，其余 60 s 兜底）
set(ASR_HOST_TEST_CASES
    host_stream_hello_features
    host_stream_load_ok
    host_stream_load_fallback_kind
    host_stream_load_fallback_engine
    host_stream_load_fallback_missing
    host_stream_load_fallback_load
    host_stream_load_fallback_oom
    host_stream_live_false_no_thread
    host_stream_d1_setlevel
    host_stream_d4_keepalive
    host_stream_f7_fault
    host_stream_hang_hb_continues
    host_stream_start_committed_minus_2s
    host_stream_utt_monotonic_text_cumulative
    host_stream_throttle
    host_stream_pause_finish_reopen
    host_stream_crash_at
    host_stream_backlog_jump
    host_stream_fake_rtf_sweep
    host_stream_diag_jump
    host_stream_diag_lockstep
    host_stream_diag_slow_step
    host_stream_diag_summary
    host_stream_diag_summary_periodic
    host_stream_diag_summary_killed
    host_stream_diag_cap
    host_stream_cancel_before_live_open
    host_stream_load_without_stream_baseline
    stream_fake_utt_monotonic
    stream_fake_text_cumulative
    stream_throttle_200ms
    stream_splice_endpoint
    stream_disabled_no_events
    stream_restart_from_committed_minus_2s
    stream_backlog_jump
    stream_fake_crash_at
    stream_fake_hang
    stream_fake_options_parse
    stream_fake_silence_endpoint
    stream_load_without_stream_baseline
    proto_roundtrip_all_messages
    proto_roundtrip_load_engine_request
    proto_roundtrip_partial_tokens
    proto_roundtrip_final_words_prob
    proto_decode_line_too_long
    proto_decode_not_json
    proto_decode_unknown_type
    proto_decode_missing_required_fields
    proto_decode_bad_field_types
    proto_decode_optional_defaults
    proto_decode_unknown_fields_ignored
    proto_decode_unicode_escapes
    proto_accepted_by_role
    proto_stream_default_fields_byte_identical
    proto_stream_all_old_messages_byte_identical
    proto_stream_legacy_decoder_ignores_new_fields
    proto_stream_legacy_decoder_ignores_stream_type
    proto_stream_new_decoder_ignores_unknown_fields
    proto_stream_roundtrip_stream_msg_fault
    proto_stream_roundtrip_load_hello_loaded
    proto_stream_decode_errors
    opts_parse_host_arguments
    opts_fake_parse_all_keys
    opts_fake_parse_errors
    opts_fake_format_roundtrip
    opts_fake_engine_requires_hooks
    engine_final_text_and_words
    engine_lang_en_mix
    engine_partial_prefix_grows
    engine_partial_noise
    engine_partial_regress
    engine_final_differs
    engine_load_fail
    engine_refine_empty
    engine_rtf_and_refine_rtf_sleep
    engine_seed_determinism
    engine_sherpa_factory_build_mode
    fakehost_script_parse_errors
    fakehost_handshake_and_loaded
    fakehost_reply_hello_custom_protocol
    fakehost_expect_skips_other_types
    fakehost_hb_stream_and_off
    fakehost_garbage_and_longline
    fakehost_crash
    fakehost_eof_exits_zero
    fakehost_quit_after_script_end
    fakehost_hang_stops_output
    live_endpoint_final_and_done
    live_partial_stream_and_seq
    live_partial_error_drops_partial_only
    live_splice_forces_cut
    live_max_segment_force_cut
    live_resume_from_16k
    live_resume_continues_seg_ids
    fault_injection_counts_per_open
    live_finish_feeds_all_committed_before_sealing
    live_restart_boundary_matches_no_restart
    live_progress_decode_ms_includes_partials
    live_quiet_progress_advances_done
    live_quiet_progress_never_passes_segment_begin
    live_set_level_disables_partial
    live_garbage_stdout_keeps_protocol_clean
    ssm_budget_first_partial
    ssm_budget_defers
    ssm_budget_resets_on_new_segment
    ssm_budget_interval_zero
    fault_crash_at_seg
    fault_oom_at_seg
    fault_illegal_instr_exit
    fault_hang_at_seg_keeps_hb
    fault_hang_all_stops_hb
    fault_load_fail_error_and_stay_alive
    host_unknown_type_ignored
    host_bad_json_exits_703
    host_too_long_line_exits_703
    host_hello_version_mismatch_exits_704
    host_open_before_load_not_ready
    host_eof_exits_zero
    host_refine_role_replay
    host_refine_role_rejects_live_commands
    utf8_path_chinese_spool_and_script
)

set(ASR_HOST_NEEDS_MODEL_CASES "")
if(SUBREC_ASR_WITH_SHERPA)
    target_sources(asr_host_tests PRIVATE test_sherpa_engine.cpp test_sherpa_model.cpp test_sherpa_stream.cpp)
    list(APPEND ASR_HOST_TEST_CASES
        stream_sherpa_config_mapping
        stream_sherpa_missing_model
        stream_paraformer_is_final
        sherpa_missing_model_files
        sherpa_model_resolution
        sherpa_missing_vad_model
        sherpa_invalid_config
        sherpa_config_mapping
        sherpa_result_timestamps
        sherpa_unloaded_engine)
    list(APPEND ASR_HOST_NEEDS_MODEL_CASES
        sherpa_growing_wav_keywords_rtf sherpa_vad_stream_boundaries)
endif()

if(SUBREC_ASR_WITH_SHERPA AND TARGET subrec_asr_engine)
    target_sources(asr_host_tests PRIVATE test_capi.cpp)
    target_include_directories(asr_host_tests PRIVATE "${SUBREC_ASR_REPO_ROOT}/tools/asr_host/capi")
    if(NOT WIN32)
        target_link_libraries(asr_host_tests PRIVATE ${CMAKE_DL_LIBS})
    endif()
    target_compile_definitions(asr_host_tests PRIVATE
        SUBREC_ASR_REAL_ENGINE_TEST=1
        SUBREC_ASR_ENGINE_DLL="$<TARGET_FILE:subrec_asr_engine>")
    add_dependencies(asr_host_tests subrec_asr_engine)
    list(APPEND ASR_HOST_TEST_CASES capi_real_engine_vad_default_missing_reports_dll_path)
    list(APPEND ASR_HOST_NEEDS_MODEL_CASES capi_sensevoice_growing_wav_keywords_rtf)
endif()

foreach(case IN LISTS ASR_HOST_TEST_CASES ASR_HOST_NEEDS_MODEL_CASES)
    add_test(NAME ${case} COMMAND asr_host_tests ${case})
    set_tests_properties(${case} PROPERTIES TIMEOUT 60)
endforeach()

# T15 的嵌套回放会再跑 live 用例；其旧 spool 文件名只有毫秒时钟和进程内计数。
# 隔离工作目录，避免与并行的同名直接用例碰撞；不改变用例断言或超时。
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/baseline-replay")
set_tests_properties(stream_load_without_stream_baseline PROPERTIES
    WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/baseline-replay")

# 需要真实模型文件的用例（仅启用 sherpa 时登记）。
# 这类用例同时打 device 标签：subrec_configure_tests 不给带 device 的用例追加 ci，
# 因此 CI 的 ctest -L "^ci$" 不会选中它们，-LE "^(device|...)$" 一并排除（不能改 .github，
# 只能复用 device 这条既有排除通道；needs_asr_model 供本机 ctest -L needs_asr_model 定向运行）。
foreach(case IN LISTS ASR_HOST_NEEDS_MODEL_CASES)
    set_property(TEST ${case} APPEND PROPERTY LABELS "device;needs_asr_model")
    set_tests_properties(${case} PROPERTIES TIMEOUT 600)
endforeach()

# 崩溃/挂起/慢速注入类：收紧超时，防止 ctest 卡死
set_tests_properties(
    stream_fake_crash_at
    stream_fake_hang
    fault_crash_at_seg
    fault_oom_at_seg
    fault_illegal_instr_exit
    fault_hang_at_seg_keeps_hb
    fault_hang_all_stops_hb
    fakehost_crash
    fakehost_hang_stops_output
    fakehost_hb_stream_and_off
    PROPERTIES TIMEOUT 30)

set_tests_properties(
    live_partial_stream_and_seq
    live_partial_error_drops_partial_only
    live_progress_decode_ms_includes_partials
    live_set_level_disables_partial
    utf8_path_chinese_spool_and_script
    PROPERTIES TIMEOUT 90)

# T22：实时喂音频的快 / 慢模型演练，正常约 11 s；内部等待上限按负载放宽（快段 8×8 s、慢段 40 s + 15 s）。
set_tests_properties(host_stream_fake_rtf_sweep PROPERTIES TIMEOUT 150)
set_tests_properties(host_stream_diag_jump host_stream_diag_lockstep PROPERTIES TIMEOUT 150)
set_tests_properties(host_stream_diag_summary_periodic host_stream_diag_summary_killed host_stream_diag_cap PROPERTIES TIMEOUT 150)

endif()   # SUBREC_BUILD_LEGACY_SUBTITLE

# 引擎里不带模型的几块（tools/asr_host/capi），直接编译源文件，不经过 DLL。
add_executable(asr_rolling_tests test_main.cpp test_rolling.cpp
    "${SUBREC_ASR_REPO_ROOT}/tools/asr_host/capi/clause_rules.cpp"
    "${SUBREC_ASR_REPO_ROOT}/tools/asr_host/capi/song_tracker.cpp"
    "${SUBREC_ASR_REPO_ROOT}/tools/asr_host/capi/rolling_draft.cpp")
set_target_properties(asr_rolling_tests PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_include_directories(asr_rolling_tests PRIVATE
    "${SUBREC_ASR_REPO_ROOT}" "${SUBREC_ASR_REPO_ROOT}/tools/asr_host/capi")
foreach(case IN ITEMS rules_speech_is_final_once_two_passes_agree rules_speech_ignores_short_clauses_and_numbers
                      rules_long_speech_settles_for_less rules_need_words_that_match_the_text
                      rules_lyrics_keep_an_early_mark_inside_the_line rules_lyrics_end_at_a_rest
                      song_listens_now_and_then song_starts_with_a_few_words song_line_ends_when_the_voice_stops
                      draft_goes_on_where_the_final_ended draft_has_no_closing_mark draft_waits_for_a_slow_recogniser
                      draft_finishes_a_sung_line pcm_window_keeps_the_timeline pcm_window_cuts_at_the_quietest_place)
    add_test(NAME ${case} COMMAND asr_rolling_tests ${case})
    set_tests_properties(${case} PROPERTIES TIMEOUT 15 LABELS "subtitle;asr_host")
endforeach()

add_executable(asr_capi_tests test_main.cpp test_capi.cpp)
set_target_properties(asr_capi_tests PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
if(WIN32)
    set_target_properties(asr_capi_tests PROPERTIES RUNTIME_OUTPUT_DIRECTORY "$<TARGET_FILE_DIR:subrec_asr_engine_fake>")
endif()
target_link_libraries(asr_capi_tests PRIVATE subrec_asr_engine_fake Threads::Threads)
if(TARGET subrec_asr_engine AND TARGET asr_host_tests)
    add_dependencies(asr_host_tests asr_capi_tests asr_rolling_tests)
endif()
foreach(case IN ITEMS capi_buffer_too_small_keeps_result_queued capi_exception_becomes_status
                      capi_bad_alloc_is_105 capi_cancel_from_other_thread capi_utf8_model_path
                      capi_vad_max_segment_rejects_small_value capi_rolling_drafts_settle_clauses
                      capi_rolling_never_cuts_inside_a_number capi_rolling_cuts_long_speech_at_marks_of_unstable_text
                      capi_rolling_hears_singing_the_detector_misses capi_rolling_stays_quiet_on_music_without_words
                      capi_rolling_keeps_a_slow_song_line_whole capi_rolling_does_not_end_a_sung_line_at_an_early_mark)
    add_test(NAME ${case} COMMAND asr_capi_tests ${case})
    set_tests_properties(${case} PROPERTIES TIMEOUT 15 LABELS "subtitle;asr_host" ENVIRONMENT "SUBREC_ASR_TEST_HOOKS=1")
endforeach()

# 按 SubRecTests 规则登记（与其他 tests/* 一致，两种进入方式都执行）：未带 device 标签的用例
# 追加 ci 标签、WIN32 上设置 PATH（编译器 bin，MinGW 运行时 DLL）、把 asr_host_tests 追加到全局
# SUBREC_TEST_TARGETS（顶层 WIN32 块 add_custom_target(subrec_tests DEPENDS ...) 收集，
# CI 的 build/ci-tests 用 --target subrec_tests 构建时随之带上 subrec-asr / subrec-asr-fakehost）。
include("${SUBREC_ASR_REPO_ROOT}/cmake/SubRecTests.cmake")
subrec_configure_tests()

if(SUBREC_ASR_WITH_SHERPA AND WIN32)
    # No DLL copies/install changes: use the supplied shared-MT distribution
    # for the test executable and its child host processes.
    foreach(case IN LISTS ASR_HOST_TEST_CASES ASR_HOST_NEEDS_MODEL_CASES)
        get_property(environment TEST ${case} PROPERTY ENVIRONMENT)
        set(sherpa_environment "")
        foreach(entry IN LISTS environment)
            if(entry MATCHES "^PATH=")
                string(REGEX REPLACE "^PATH=" "" old_path "${entry}")
                set(entry "PATH=${SHERPA_ONNX_ROOT}/bin;${SHERPA_ONNX_LIBRARY_DIR};${old_path}")
                string(REPLACE ";" "\\;" entry "${entry}")
            endif()
            list(APPEND sherpa_environment "${entry}")
        endforeach()
        set_tests_properties(${case} PROPERTIES ENVIRONMENT "${sherpa_environment}")
    endforeach()
endif()
