find_package(Qt6 REQUIRED COMPONENTS Test Network)
if(SUBREC_BUILD_LEGACY_SUBTITLE)   # 旧管线：SubtitleJobRunner 和经它运行的服务
add_executable(subtitle_d_service_tests service_tests.cpp)
set_target_properties(subtitle_d_service_tests PROPERTIES AUTOMOC ON)
target_link_libraries(subtitle_d_service_tests PRIVATE subtitle_service subtitle_models Qt6::Test Qt6::Network)
target_compile_definitions(subtitle_d_service_tests PRIVATE
    ASR_EXE="$<TARGET_FILE:subrec-asr>" FAKEHOST_EXE="$<TARGET_FILE:subrec-asr-fakehost>"
    SUBREC_TAP_HAS_FFMPEG=$<BOOL:${SUBREC_TAP_HAS_FFMPEG}>)
if(SUBREC_TAP_HAS_FFMPEG)
    target_include_directories(subtitle_d_service_tests PRIVATE "${SUBREC_TAP_FFMPEG_INCLUDE}")
endif()
add_dependencies(subtitle_d_service_tests subrec-asr subrec-asr-fakehost)
set(cases realtime_finalize rtf_l1 rtf_l2 crash_recovery hang_recovery poison_segment poison_final_interval poison_partial_segment partial_drop_stall_no_timeout partial_hang_timeout splice_final_hang_timeout oom_l1_l3
    illegal_instruction protocol_exit_191 end_false shutdown_incomplete current_split pause_splice_late_commit live_config restore_live
    fifo_preemption service_end_false service_shutdown service_throttle)
list(APPEND cases service_health_l3 service_engine_request_provider)
list(APPEND cases rec_startup_baseline)
list(APPEND cases rec_evidence)
list(APPEND cases rec_probe_clear rec_probe_confirmed rec_probe_capture_paused rec_probe_finishing rec_probe_restore_live)
list(APPEND cases stream_stub_forwarding)   # T14 (A7/A8/A9)
list(APPEND cases stream_features_missing_baseline stream_load_with_feature stream_loaded_fallback_reason
    stream_fault_disables stream_d5_stuck_restart stream_d6_oom stream_d6_reload_keeps_disabled
    stream_d6_stale_provider stream_lag_no_value_when_paused_or_l1)   # T19 (D streaming wiring)
list(APPEND cases stream_loaded_fallback_all_reasons stream_f9_crash_disables
    stream_f16_finishing_no_stream)   # T22 (integration review)
list(APPEND cases stream_f8_no_stream stream_f8_stuck_restart stream_f8_progress
    stream_f8_band stream_f8_band_reset stream_f8_cap)
if(SUBREC_TAP_HAS_FFMPEG)
    list(APPEND cases tap_realtime tap_rtf_l1 tap_rtf_l2 tap_crash tap_hang tap_poison tap_oom tap_illegal)
endif()
foreach(case IN LISTS cases)
    add_test(NAME subtitle_d_service_${case} COMMAND subtitle_d_service_tests ${case})
    set_tests_properties(subtitle_d_service_${case} PROPERTIES TIMEOUT 30 LABELS "subtitle;service;D")
endforeach()
endif()   # SUBREC_BUILD_LEGACY_SUBTITLE
if(SUBREC_TAP_HAS_FFMPEG)
    add_executable(subtitle_session_tests session_tests.cpp)
    set_target_properties(subtitle_session_tests PROPERTIES AUTOMOC ON)
    target_link_libraries(subtitle_session_tests PRIVATE subtitle_service Qt6::Test)
    target_include_directories(subtitle_session_tests PRIVATE "${SUBREC_TAP_FFMPEG_INCLUDE}")
    target_compile_definitions(subtitle_session_tests PRIVATE SUBREC_TAP_HAS_FFMPEG=1)
    set(legacy_switch_cases)
    if(SUBREC_BUILD_LEGACY_SUBTITLE)
        target_compile_definitions(subtitle_session_tests PRIVATE SUBREC_LEGACY_SUBTITLE=1 ASR_EXE="$<TARGET_FILE:subrec-asr>")
        add_dependencies(subtitle_session_tests subrec-asr)
        set(legacy_switch_cases service_pipeline_switch_obs_legacy service_pipeline_compatibility_defaults)
    else()
        set(legacy_switch_cases service_without_the_old_pipeline_uses_obs)
    endif()
    foreach(case IN ITEMS ${legacy_switch_cases} session_final_to_srt_part_throttled session_finalize_writes_srt_atomically
            session_boundary_blocks_cue_crossing session_backend_open_failure_sets_unavailable
            session_dropped_ranges_logged service_obs_engine_preflight
            service_shutdown_while_finishing service_shutdown_drains_recording
            service_backend_failure_preserves_part service_cancel_preserves_part
            session_pts_gap_is_not_lag session_drop_boundary_and_finalize_context
            session_pts_gap_followed_by_lag_drops_are_classified
            session_obs_tick_excludes_pts_gap_from_drop_metrics
            session_auxiliary_write_failures session_progress_throttled
            session_obs_tick_diagnostics
            session_obs_nonstream_final_updates_current_split
            obs_vad_final_updates_current_line_and_clears_on_splice
            obs_vad_final_current_line_clears_on_end_failure_and_cancel
            obs_drafts_come_from_the_final_model_by_default
            obs_threads_default_follows_the_cpu_and_the_setting_wins
            session_glossary_corrects_drafts_and_finals
            word_packs_come_from_the_program_and_the_folder
            word_packs_follow_the_files
            word_packs_switch_while_recording
            obs_late_final_after_end_is_not_published
            obs_live_final_is_observed_within_one_tick)
        add_test(NAME ${case} COMMAND subtitle_session_tests ${case})
        set_tests_properties(${case} PROPERTIES TIMEOUT 20 LABELS "subtitle;service;obs")
    endforeach()
else()
    message(WARNING "FFmpeg headers not found: OBS session/service tests are NOT registered.")
endif()
include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/SubRecTests.cmake")
subrec_configure_tests()
