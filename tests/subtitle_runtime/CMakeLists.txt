add_executable(subtitle_runtime_tests runtime_tests.cpp fake_asr_backend.h)
set_target_properties(subtitle_runtime_tests PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_link_libraries(subtitle_runtime_tests PRIVATE subtitle_runtime)
target_compile_definitions(subtitle_runtime_tests PRIVATE SUBREC_TAP_HAS_FFMPEG=$<BOOL:${SUBREC_TAP_HAS_FFMPEG}>)
set(runtime_cases timeline_pause_boundaries_monotonic)
if(SUBREC_TAP_HAS_FFMPEG)
    target_include_directories(subtitle_runtime_tests PRIVATE "${SUBREC_TAP_FFMPEG_INCLUDE}")
    list(APPEND runtime_cases
        worker_feeds_contiguous_16k
        worker_gap_fill_zero
        worker_lag_drop_oldest_marks_boundary
        worker_archive_receives_full_audio_before_drop
        worker_splice_forwards_boundary
        worker_eof_flushes_backend
        worker_abort_skips_flush
        worker_backend_failure_reports_once_and_keeps_draining
        worker_tap_emergency_drop
    )
endif()
foreach(case IN LISTS runtime_cases)
    add_test(NAME subtitle_runtime_${case} COMMAND subtitle_runtime_tests ${case})
    set_tests_properties(subtitle_runtime_${case} PROPERTIES TIMEOUT 30 LABELS "subtitle;runtime")
endforeach()
include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/SubRecTests.cmake")
subrec_configure_tests()
