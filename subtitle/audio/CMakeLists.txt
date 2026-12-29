# 工作包 A 独占。
find_package(Threads REQUIRED)
add_library(subtitle_audio STATIC
    mono_resampler_16k.h
    mono_resampler_16k.cpp
)
target_link_libraries(subtitle_audio PUBLIC subtitle_headers subtitle_tap Threads::Threads)
