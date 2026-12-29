# 文字处理链（进程内管线）。新环节在这里加自己的 .h/.cpp。
add_library(subtitle_text STATIC
    text_pipeline.h
    text_pipeline.cpp
    glossary_stage.h
    glossary_stage.cpp
)
set_target_properties(subtitle_text PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_link_libraries(subtitle_text PUBLIC subtitle_headers subtitle_core)
