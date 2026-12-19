find_package(Qt6 REQUIRED COMPONENTS Test Network)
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
list(APPEND cases stream_model_settings stream_model_missing stream_model_disabled_restart)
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
include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/SubRecTests.cmake")
subrec_configure_tests()
