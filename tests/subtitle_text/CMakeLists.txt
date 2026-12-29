add_executable(subtitle_text_tests text_tests.cpp)
set_target_properties(subtitle_text_tests PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_link_libraries(subtitle_text_tests PRIVATE subtitle_text subtitle_live)
foreach(case IN ITEMS stages_run_in_order drafts_skip_stages_for_finals a_cleared_sentence_stops_there
                      a_cleared_final_is_recorded_as_dropped glossary_stage_corrects_drafts_and_finals
                      glossary_stage_keeps_word_times glossary_stage_switches_while_running)
    add_test(NAME subtitle_text_${case} COMMAND subtitle_text_tests ${case})
    set_tests_properties(subtitle_text_${case} PROPERTIES TIMEOUT 30 LABELS "subtitle;text")
endforeach()
include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/SubRecTests.cmake")
subrec_configure_tests()
