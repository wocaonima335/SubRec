# local_agreement / sentence_fixer / subtitle_merger 归工作包 H。两条管线共用。
add_library(subtitle_live STATIC
    local_agreement.h
    sentence_fixer.h
    subtitle_merger.h
    local_agreement.cpp
    sentence_fixer.cpp
    subtitle_merger.cpp
)
target_link_libraries(subtitle_live PUBLIC subtitle_headers subtitle_core)
