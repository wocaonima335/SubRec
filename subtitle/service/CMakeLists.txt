# service_stubs.cpp 及 subtitle_service / subtitle_job_runner 归工作包 D；refine_scheduler 归工作包 R（M2）。
add_library(subtitle_service STATIC
    subtitle_service.h
    subtitle_job_runner.h
    subtitle_service.cpp
    # 管线接口和两条管线
    subtitle_pipeline.h
    pipeline_support.h
    pipeline_support.cpp
    obs_pipeline.h
    obs_pipeline.cpp
    legacy_pipeline.h
    legacy_pipeline.cpp
    subtitle_session.h
    subtitle_session.cpp
    subtitle_job_runner.cpp
    word_packs.h
    word_packs.cpp
    word_packs.qrc
    # ---- R ----
    refine_scheduler.h
    refine_scheduler.cpp
)
set_target_properties(subtitle_service PROPERTIES AUTOMOC ON AUTORCC ON)
target_link_libraries(subtitle_service PUBLIC
    subtitle_runtime
    subtitle_headers subtitle_host subtitle_live subtitle_text subtitle_audio subtitle_tap subtitle_core Qt6::Core)
