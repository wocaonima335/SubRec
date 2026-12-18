# Registered inside SUBREC_BUILD_SUBTITLE: plan B leaves OFF builds unchanged.
add_executable(autotest_ui_selection_tests autotest_ui_selection_tests.cpp)
target_compile_features(autotest_ui_selection_tests PRIVATE cxx_std_17)
target_include_directories(autotest_ui_selection_tests PRIVATE ../..)
target_link_libraries(autotest_ui_selection_tests PRIVATE Qt6::Core)
add_test(NAME autotest_ui_selection COMMAND autotest_ui_selection_tests)
set_tests_properties(autotest_ui_selection PROPERTIES TIMEOUT 10 LABELS "ci;autotest")

find_package(Qt6 REQUIRED COMPONENTS Test)
add_executable(autotest_stream_diag_tests autotest_stream_diag_tests.cpp)
set_target_properties(autotest_stream_diag_tests PROPERTIES AUTOMOC ON)
target_compile_features(autotest_stream_diag_tests PRIVATE cxx_std_17)
target_include_directories(autotest_stream_diag_tests PRIVATE ../..)
target_link_libraries(autotest_stream_diag_tests PRIVATE Qt6::Core Qt6::Test)
if(MSVC)
    target_compile_options(autotest_stream_diag_tests PRIVATE /W4 /utf-8)
endif()
foreach(case IN ITEMS metrics splitting time_boundaries final_matching json_and_log environment_and_ui optional_export)
    add_test(NAME autotest_stream_${case} COMMAND autotest_stream_diag_tests ${case})
    set_tests_properties(autotest_stream_${case} PROPERTIES TIMEOUT 10 LABELS "ci;autotest")
endforeach()

add_executable(autotest_subtitle_tests autotest_subtitle_tests.cpp)
set_target_properties(autotest_subtitle_tests PROPERTIES AUTOMOC ON)
target_link_libraries(autotest_subtitle_tests PRIVATE subtitle_core Qt6::Core Qt6::Test)
if(MSVC)
    target_compile_options(autotest_subtitle_tests PRIVATE /W4 /utf-8)
endif()
foreach(case IN ITEMS clean_done leftover_part incomplete splice_mismatch min_end_ms rec_l3 invalid_output)
    add_test(NAME autotest_subtitle_${case} COMMAND autotest_subtitle_tests ${case})
    set_tests_properties(autotest_subtitle_${case} PROPERTIES TIMEOUT 10 LABELS "ci;autotest")
endforeach()

find_package(Python3 QUIET COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    add_test(NAME autotest_stream_to_cer COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/test_stream_to_cer.py")
    set_tests_properties(autotest_stream_to_cer PROPERTIES TIMEOUT 15 LABELS "ci;autotest")
    add_test(NAME autotest_t24_stream_observe COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/test_t24_stream_observe.py")
    set_tests_properties(autotest_t24_stream_observe PROPERTIES TIMEOUT 15 LABELS "ci;autotest")
endif()

if(SUBREC_BUILD_NEW_UI)
    # The existing ExternalProject builds the isolated UI harness as part of all.
    # Forward this test separately so the parent's -L ci selection includes it.
    add_test(NAME autotest_new_ui_contract COMMAND "${CMAKE_CTEST_COMMAND}"
        --test-dir "${CMAKE_BINARY_DIR}/ui-tests"
        -R "^autotest_new_ui_contract$" --output-on-failure --no-tests=error)
    set_tests_properties(autotest_new_ui_contract PROPERTIES TIMEOUT 30
        LABELS "ci;ui;autotest"
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_QUICK_BACKEND=software")
endif()

include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/SubRecTests.cmake")
subrec_configure_tests()
