# 旧管线（asr/pipeline=legacy，独立识别程序 subrec-asr.exe）的全部代码，只为对照保留。
# -DSUBREC_BUILD_LEGACY_SUBTITLE=OFF 时除 subtitle_recording_health 外都不编译，进程内管线不受影响。
# 识别程序本身在 tools/asr_host/legacy/。

# 录制线程仍在收集丢帧证据（只有旧管线使用），所以这一个总是编译；删除旧管线时连同录制端的收集一起删。
add_library(subtitle_recording_health STATIC recording_health.h recording_health.cpp)
target_link_libraries(subtitle_recording_health PUBLIC subtitle_headers)
if(NOT SUBREC_BUILD_LEGACY_SUBTITLE)
    return()
endif()

find_package(Threads REQUIRED)
# asr_protocol.h/.cpp：tools/asr_host/legacy 的识别程序直接编译同一个 .cpp。
add_library(subtitle_protocol STATIC asr_protocol.h asr_protocol.cpp)
target_link_libraries(subtitle_protocol PUBLIC subtitle_headers)

add_library(subtitle_legacy_core STATIC
    pcm_spool.h pcm_spool.cpp
    ingest_worker.h ingest_worker.cpp
    degrade_controller.h degrade_controller.cpp
    host_watchdog.h host_watchdog.cpp
)
target_link_libraries(subtitle_legacy_core PUBLIC
    subtitle_headers subtitle_recording_health subtitle_audio subtitle_tap Threads::Threads)

if(SUBREC_SUBTITLE_HAS_QT)
    add_library(subtitle_host STATIC
        job_limits.h
        asr_host_client.h
        asr_host_client_factory.h
        asr_host_client.cpp
    )
    set_target_properties(subtitle_host PROPERTIES AUTOMOC ON)
    target_link_libraries(subtitle_host PUBLIC subtitle_headers subtitle_protocol Qt6::Core)

    add_library(subtitle_legacy STATIC
        legacy_pipeline.h
        legacy_pipeline.cpp
        subtitle_job_runner.h
        subtitle_job_runner.cpp
        # M2 精修调度，未实现，依赖识别程序
        refine_scheduler.h
        refine_scheduler.cpp
    )
    set_target_properties(subtitle_legacy PROPERTIES AUTOMOC ON)
    target_link_libraries(subtitle_legacy PUBLIC
        subtitle_pipeline subtitle_legacy_core subtitle_host subtitle_live Qt6::Core)
endif()
