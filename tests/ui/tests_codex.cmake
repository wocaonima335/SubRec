# Owned by Codex. Unit tests for B1–B4, U6–U8, H1, H3, FB1 (UI_BATCH_PLAN.md §2).
# Pattern: add_executable(<name>_tests <name>_tests.cpp), link ui_module and/or
# ui_test_shell_batch2, add_test(... LABELS "ui"). Empty until the modules land.

# QtTest arguments: one plain-text log file per test in subrec_ui_test_log_dir (see
# CMakeLists.txt) plus the usual plain text on stdout. Two -o loggers do not change the
# exit code (number of failed functions). QtTest splits -o at the first ',', so the
# build path must not contain one.
function(subrec_ui_qtest_args out name)
    set(${out} -o "${subrec_ui_test_log_dir}/${name}.txt,txt" -o "-,txt" PARENT_SCOPE)
endfunction()

add_executable(key_chord_tests ${CMAKE_CURRENT_LIST_DIR}/key_chord_tests.cpp)
target_link_libraries(key_chord_tests PRIVATE ui_test_shell_batch2)
subrec_ui_qtest_args(key_chord_args key_chord_tests)
add_test(NAME key_chord_tests COMMAND key_chord_tests ${key_chord_args})
set_tests_properties(key_chord_tests PROPERTIES LABELS "ui")

find_package(Qt6 REQUIRED COMPONENTS Test)
set_target_properties(key_chord_tests PROPERTIES AUTOMOC ON)
target_link_libraries(key_chord_tests PRIVATE Qt6::Test)
foreach(suite IN ITEMS recorder_view shell_view output_naming audio_level_monitor
                       floating_bar_policy hotkey_controller recording_library subtitle_view window_resize_handler)
    qt_add_executable(${suite}_tests ${CMAKE_CURRENT_LIST_DIR}/${suite}_tests.cpp)
    target_link_libraries(${suite}_tests PRIVATE ui_module ui_test_shell_batch2 Qt6::Test Qt6::Quick Qt6::Widgets)
    subrec_ui_qtest_args(qtest_args ${suite}_tests)
    add_test(NAME ${suite}_tests COMMAND ${suite}_tests ${qtest_args})
    set_tests_properties(${suite}_tests PROPERTIES TIMEOUT 30 LABELS "ui"
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QSG_RHI_BACKEND=software")
endforeach()

# Reuse the existing shell regressions without changing their shared CMake file.
foreach(suite IN ITEMS shell_logic shell_settings tray_menu_model)
    add_executable(ui_${suite}_tests ${subrec_root}/tests/shell/${suite}_tests.cpp)
    target_link_libraries(ui_${suite}_tests PRIVATE shell_module ui_test_shell_batch2 Qt6::Widgets)
endforeach()
qt_add_executable(ui_window_controller_tests
    ${subrec_root}/tests/shell/window_controller_tests.cpp
    ${subrec_root}/tests/shell/fakes/tray_controller.cpp
    ${subrec_root}/tests/shell/fakes/observable_recorder.h
    ${subrec_root}/shell/window_controller.cpp ${subrec_root}/shell/window_controller.h
    ${subrec_root}/shell/shell_state_source.cpp ${subrec_root}/shell/shell_state_source.h
    ${subrec_root}/shell/capture_exclusion.cpp ${subrec_root}/shell/capture_exclusion.h
    ${subrec_root}/shell/power_request.cpp ${subrec_root}/shell/power_request.h
    ${subrec_root}/shell/tray_controller.h)
target_compile_definitions(ui_window_controller_tests PRIVATE SUBREC_SHELL_CONTROLLER_TEST_DOUBLES=1)
target_include_directories(ui_window_controller_tests PRIVATE ${subrec_root}/tests/shell)
target_link_libraries(ui_window_controller_tests PRIVATE ui_test_shell_batch2 Qt6::Quick Qt6::Widgets)
if(WIN32)
    target_link_libraries(ui_window_controller_tests PRIVATE user32)
endif()
function(codex_shell_modes suite)
    foreach(mode IN LISTS ARGN)
        add_test(NAME ui_${suite}_${mode} COMMAND ui_${suite}_tests ${mode})
        set_tests_properties(ui_${suite}_${mode} PROPERTIES TIMEOUT 30 LABELS "ui;shell"
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QSG_RHI_BACKEND=software")
    endforeach()
endfunction()
codex_shell_modes(shell_logic close minimize exit notifications exclusion states)
codex_shell_modes(shell_settings defaults roundtrip signals invalid unsupported autotest_isolated floating)
codex_shell_modes(tray_menu_model model tooltip icons tray)
codex_shell_modes(window_controller start actions visibility close no-tray source batch2)

# QML interaction checks live with their owning backend suites.
target_link_libraries(recording_library_tests PRIVATE ui_moduleplugin)
target_link_libraries(subtitle_view_tests PRIVATE ui_moduleplugin)
target_link_libraries(window_resize_handler_tests PRIVATE ui_moduleplugin)

# COD-10: complete AppWindow contract with fake recorder/GL, no capture or ASR.
qt_add_executable(autotest_new_ui_contract_tests autotest_new_ui_contract_tests.cpp)
target_link_libraries(autotest_new_ui_contract_tests PRIVATE
    ui_module ui_moduleplugin ui_test_shell_batch2 Qt6::Test Qt6::Quick Qt6::Widgets)
subrec_ui_qtest_args(autotest_contract_args autotest_new_ui_contract_tests)
add_test(NAME autotest_new_ui_contract
    COMMAND autotest_new_ui_contract_tests ${autotest_contract_args})
set_tests_properties(autotest_new_ui_contract PROPERTIES TIMEOUT 30
    LABELS "ci;ui;autotest"
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_QUICK_BACKEND=software")
