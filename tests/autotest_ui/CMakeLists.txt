# Registered inside SUBREC_BUILD_SUBTITLE: plan B leaves OFF builds unchanged.
add_executable(autotest_ui_selection_tests autotest_ui_selection_tests.cpp)
target_compile_features(autotest_ui_selection_tests PRIVATE cxx_std_17)
target_include_directories(autotest_ui_selection_tests PRIVATE ../..)
target_link_libraries(autotest_ui_selection_tests PRIVATE Qt6::Core)
add_test(NAME autotest_ui_selection COMMAND autotest_ui_selection_tests)
set_tests_properties(autotest_ui_selection PROPERTIES TIMEOUT 10 LABELS "ci;autotest")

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
