find_package(Threads REQUIRED)
add_library(subtitle_runtime STATIC
    asr_backend.h asr_backend.cpp
    asr_engine_library.h asr_engine_library.cpp
    inprocess_dll_backend.h inprocess_dll_backend.cpp
    audio_archive_sink.h
    offline_finalizer.h
    timeline_mapper.h
    live_asr_worker.h live_asr_worker.cpp
)
set_target_properties(subtitle_runtime PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_include_directories(subtitle_runtime PUBLIC "${SUBREC_SUBTITLE_INCLUDE_ROOT}/tools/asr_host/capi")
target_link_libraries(subtitle_runtime PUBLIC subtitle_headers subtitle_audio subtitle_tap Threads::Threads)
if(NOT WIN32)
    target_link_libraries(subtitle_runtime PRIVATE ${CMAKE_DL_LIBS})
endif()
