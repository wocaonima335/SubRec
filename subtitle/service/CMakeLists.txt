# subtitle_pipeline：管线接口（subtitle_pipeline.h）和各条管线共用的小工具。
add_library(subtitle_pipeline STATIC
    subtitle_diagnostics.h
    subtitle_metatypes.h
    subtitle_pipeline.h
    pipeline_support.h
    pipeline_support.cpp
)
target_link_libraries(subtitle_pipeline PUBLIC subtitle_headers subtitle_core Qt6::Core)

# subtitle_service：界面用的字幕服务和进程内管线（obs_pipeline、subtitle_session）。
add_library(subtitle_service STATIC
    subtitle_service.h
    subtitle_service.cpp
    obs_pipeline.h
    obs_pipeline.cpp
    subtitle_session.h
    subtitle_session.cpp
    word_packs.h
    word_packs.cpp
    word_packs.qrc
)
set_target_properties(subtitle_service PROPERTIES AUTOMOC ON AUTORCC ON)
target_link_libraries(subtitle_service PUBLIC
    subtitle_pipeline subtitle_runtime
    subtitle_headers subtitle_live subtitle_text subtitle_audio subtitle_tap subtitle_core Qt6::Core)
if(SUBREC_BUILD_LEGACY_SUBTITLE)
    target_link_libraries(subtitle_service PUBLIC subtitle_legacy)
    target_compile_definitions(subtitle_service PRIVATE SUBREC_LEGACY_SUBTITLE=1)
endif()
