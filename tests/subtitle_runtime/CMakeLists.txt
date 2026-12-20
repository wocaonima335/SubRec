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
        worker_large_gap_limits_queued_silence
        worker_lag_drop_oldest_marks_boundary
        worker_archive_receives_full_audio_before_drop
        worker_splice_forwards_boundary
        worker_eof_flushes_backend
        worker_eof_keeps_queued_audio
        worker_abort_skips_flush
        worker_stop_during_close_no_cancel_after_close
        worker_destructor_stops_running_thread
        worker_backend_failure_reports_once_and_keeps_draining
        worker_backend_throws_reports_internal_error
        worker_sink_throws_keeps_draining
        worker_lag_policy_validation
        worker_tap_emergency_drop
        worker_emergency_drop_then_pts_gap_keeps_backend_contiguous
    )
else()
    message(WARNING "FFmpeg headers not found: LiveAsrWorker tests are NOT registered; timeline and DLL tests will run.")
endif()
foreach(case IN LISTS runtime_cases)
    add_test(NAME subtitle_runtime_${case} COMMAND subtitle_runtime_tests ${case})
    set_tests_properties(subtitle_runtime_${case} PROPERTIES TIMEOUT 30 LABELS "subtitle;runtime")
endforeach()

if(SUBREC_SUBTITLE_STANDALONE AND NOT SUBREC_SUBTITLE_HAS_QT AND NOT TARGET subrec_asr_engine_fake)
    set(SUBREC_ASR_BUILD_TESTS OFF)
    add_subdirectory("${SUBREC_SUBTITLE_INCLUDE_ROOT}/tools/asr_host" asr_host EXCLUDE_FROM_ALL)
endif()
foreach(fixture IN ITEMS capi_wrong_version capi_missing_symbol)
    add_library(${fixture} SHARED capi_test_library.cpp)
    target_link_libraries(${fixture} PRIVATE subtitle_headers)
    target_compile_definitions(${fixture} PRIVATE SUBREC_ASR_CAPI_BUILD)
    set_target_properties(${fixture} PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
endforeach()
target_compile_definitions(capi_wrong_version PRIVATE SUBREC_TEST_WRONG_VERSION=1)
target_compile_definitions(capi_missing_symbol PRIVATE subrec_asr_last_error=missing_last_error)

add_executable(capi_loader_tests capi_loader_tests.cpp ../asr_host/test_main.cpp)
set_target_properties(capi_loader_tests PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_link_libraries(capi_loader_tests PRIVATE subtitle_runtime)
target_compile_definitions(capi_loader_tests PRIVATE
    FAKE_DLL="$<TARGET_FILE:subrec_asr_engine_fake>"
    WRONG_VERSION_DLL="$<TARGET_FILE:capi_wrong_version>"
    MISSING_SYMBOL_DLL="$<TARGET_FILE:capi_missing_symbol>")
add_dependencies(capi_loader_tests subrec_asr_engine_fake capi_wrong_version capi_missing_symbol)
if(MSVC)
    target_compile_options(capi_loader_tests PRIVATE /utf-8)
endif()
set(capi_loader_cases capi_version_mismatch_is_302 capi_missing_dll_is_301
                      capi_missing_symbol_is_302 inproc_backend_roundtrip_fake_dll)
if(WIN32)
    add_library(capi_sibling_dependency SHARED capi_sibling_dependency.cpp)
    add_library(capi_with_sibling SHARED capi_test_library.cpp)
    set_target_properties(capi_with_sibling capi_sibling_dependency PROPERTIES
        AUTOMOC OFF AUTOUIC OFF AUTORCC OFF RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/capi-siblings")
    target_link_libraries(capi_sibling_dependency PRIVATE subtitle_headers)
    target_link_libraries(capi_with_sibling PRIVATE subtitle_headers capi_sibling_dependency)
    target_compile_definitions(capi_with_sibling PRIVATE SUBREC_ASR_CAPI_BUILD SUBREC_TEST_SIBLING_DEPENDENCY)
    target_compile_definitions(capi_loader_tests PRIVATE
        SIBLING_DLL="$<TARGET_FILE:capi_with_sibling>"
        SIBLING_DEPENDENCY_NAME="$<TARGET_FILE_NAME:capi_sibling_dependency>")
    add_dependencies(capi_loader_tests capi_with_sibling)
    list(APPEND capi_loader_cases capi_altered_search_path_resolves_sibling_dependency
                                 capi_missing_sibling_dependency_is_301)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(capi_loader_tests PRIVATE ${CMAKE_DL_LIBS})
    list(APPEND capi_loader_cases capi_load_failure_includes_dlerror)
endif()
foreach(case IN LISTS capi_loader_cases)
    add_test(NAME ${case} COMMAND capi_loader_tests ${case})
    set_tests_properties(${case} PROPERTIES TIMEOUT 20 LABELS "subtitle;runtime" ENVIRONMENT "SUBREC_ASR_TEST_HOOKS=1")
endforeach()
include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/SubRecTests.cmake")
subrec_configure_tests()
