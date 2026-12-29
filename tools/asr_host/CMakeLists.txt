# subrec-asr：AI 字幕识别宿主子进程（工作包 C，ZCode 终端）。design-live-v2.md §9.1、§10.3 C、§11.1；D12（MSVC）。
#
# 源码目录 tools/asr_host/；安装目录名仍是 asr/（运行时 {app}\asr\subrec-asr.exe），二者不要混淆。
# 不依赖 Qt、FFmpeg。默认不链接 sherpa-onnx；显式开启时只用本地依赖，不下载任何模型。两种用法：
#   1) 独立（发布宿主按 D12 用 MSVC）：cmake -S tools/asr_host -B build-asr && cmake --build build-asr
#   2) 仓库内：顶层 -DSUBREC_BUILD_SUBTITLE=ON 时随 subtitle/ 一起 add_subdirectory(tools/asr_host)，
#      用主程序工具链（MinGW）编译，只作编译检查；appSubRec 不依赖它，也不复制到输出目录（I5 由包 G 做）。
#
# 目标
#   subrec_asr_core          宿主内部库：协议 IO、spool 尾随读取、段状态机、父看门、引擎/VAD 工厂、
#                            假引擎 + 共享的协议编解码
#   subrec-asr               宿主可执行文件
#   subrec-asr-fakehost      进程外假宿主（脚本回放协议，供主进程测试）
#
# 与主进程共享的只有三个纯 C++17 头 subtitle/subtitle_types.h、subtitle/subtitle_error.h、
# subtitle/legacy/asr_protocol.h，以及 subtitle/legacy/asr_protocol.cpp（直接编译进来，不经 subtitle/ 的 CMake）。
# host_stubs.cpp 已按工作包规则删除并拆分为各同名 .cpp。

cmake_minimum_required(VERSION 3.16)
project(SubRecAsrHost LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(MSVC)
    # sherpa-onnx v2.0.2 shared-MT 包为静态 CRT（D12）；宿主与之保持一致。
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    add_compile_options(/utf-8 /W4)
    add_compile_definitions(NOMINMAX)
endif()

get_filename_component(SUBREC_ASR_REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(SUBREC_ASR_VERSION "0.0.0-m0" CACHE STRING "subrec-asr version string reported in hello")

find_package(Threads REQUIRED)
option(SUBREC_ASR_WITH_SHERPA "Build the SenseVoice and Silero engines using the sherpa-onnx C API" OFF)

option(SUBREC_BUILD_LEGACY_SUBTITLE "Build the old subtitle pipeline (asr/pipeline=legacy) and its recogniser program" ON)

# ---- 旧管线的独立识别程序（legacy/）----
if(SUBREC_BUILD_LEGACY_SUBTITLE)
add_library(subrec_asr_core STATIC
    src/asr_engine.h
    src/asr_engine.cpp
    src/stream_engine.cpp
    src/engine_fake_stream.h
    src/engine_fake_stream.cpp
    legacy/stream_channel.h
    legacy/stream_channel.cpp
    src/engine_fake.h
    src/engine_fake.cpp
    src/fake_hooks.h
    legacy/host_options.h
    legacy/host_options.cpp
    legacy/host_runtime.h
    legacy/host_runtime.cpp
    legacy/protocol_io.cpp
    legacy/segment_state_machine.cpp
    legacy/spool_tail_reader.cpp
    legacy/parent_watch.cpp
    "${SUBREC_ASR_REPO_ROOT}/subtitle/legacy/asr_protocol.h"
    "${SUBREC_ASR_REPO_ROOT}/subtitle/legacy/asr_protocol.cpp"
)
# include 根 = 仓库根，只为了 "subtitle/..." 这三个共享头；宿主代码不得 include subtitle/ 下其他文件。
target_include_directories(subrec_asr_core PUBLIC
    "${SUBREC_ASR_REPO_ROOT}"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/legacy")
target_compile_definitions(subrec_asr_core PUBLIC SUBREC_ASR_VERSION="${SUBREC_ASR_VERSION}")
target_link_libraries(subrec_asr_core PUBLIC Threads::Threads)
if(WIN32)
    target_link_libraries(subrec_asr_core PUBLIC psapi)   # GetProcessMemoryInfo
endif()
endif()
if(SUBREC_ASR_WITH_SHERPA)
    set(SHERPA_ONNX_ROOT "$ENV{SHERPA_ONNX_ROOT}" CACHE PATH "Local sherpa-onnx C API distribution")
    find_path(SHERPA_ONNX_INCLUDE_DIR NAMES sherpa-onnx/c-api/c-api.h
        HINTS "${SHERPA_ONNX_ROOT}" PATH_SUFFIXES include)
    find_library(SHERPA_ONNX_C_API_LIBRARY NAMES sherpa-onnx-c-api
        HINTS "${SHERPA_ONNX_ROOT}" PATH_SUFFIXES lib)
    if(NOT SHERPA_ONNX_INCLUDE_DIR OR NOT SHERPA_ONNX_C_API_LIBRARY)
        message(FATAL_ERROR "SUBREC_ASR_WITH_SHERPA=ON requires the local sherpa-onnx C API header and library. Set SHERPA_ONNX_ROOT to a distribution containing include/sherpa-onnx/c-api/c-api.h and lib/sherpa-onnx-c-api.")
    endif()
    if(TARGET subrec_asr_core)
        target_sources(subrec_asr_core PRIVATE src/engine_sherpa.h src/engine_sherpa.cpp
            src/engine_sherpa_stream.h src/engine_sherpa_stream.cpp)
        target_compile_definitions(subrec_asr_core PUBLIC SUBREC_ASR_HAS_SHERPA=1)
        target_include_directories(subrec_asr_core PUBLIC "${SHERPA_ONNX_INCLUDE_DIR}")
        target_link_libraries(subrec_asr_core PUBLIC "${SHERPA_ONNX_C_API_LIBRARY}")
    endif()
    get_filename_component(SHERPA_ONNX_LIBRARY_DIR "${SHERPA_ONNX_C_API_LIBRARY}" DIRECTORY)
    # Build-tree executables (including tests) can find the local shared libraries.
    list(APPEND CMAKE_BUILD_RPATH "${SHERPA_ONNX_LIBRARY_DIR}")
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        find_library(SHERPA_ONNX_RUNTIME_LIBRARY NAMES onnxruntime
            HINTS "${SHERPA_ONNX_ROOT}" PATH_SUFFIXES lib)
        if(SHERPA_ONNX_RUNTIME_LIBRARY AND TARGET subrec_asr_core)
            target_link_libraries(subrec_asr_core PUBLIC "${SHERPA_ONNX_RUNTIME_LIBRARY}")
            get_filename_component(SHERPA_ONNX_RUNTIME_DIR "${SHERPA_ONNX_RUNTIME_LIBRARY}" DIRECTORY)
            list(APPEND CMAKE_BUILD_RPATH "${SHERPA_ONNX_RUNTIME_DIR}")
        endif()
    endif()
endif()
if(SUBREC_BUILD_LEGACY_SUBTITLE)
add_executable(subrec-asr legacy/main.cpp)
target_link_libraries(subrec-asr PRIVATE subrec_asr_core)

add_executable(subrec-asr-fakehost
    legacy/fake_host/fake_host_script.h
    legacy/fake_host/fake_host_script.cpp
    legacy/fake_host/fake_host_main.cpp
    "${SUBREC_ASR_REPO_ROOT}/subtitle/legacy/asr_protocol.h"
    "${SUBREC_ASR_REPO_ROOT}/subtitle/legacy/asr_protocol.cpp")
target_include_directories(subrec-asr-fakehost PRIVATE "${SUBREC_ASR_REPO_ROOT}")

# wmain 入口：MinGW 需要 -municode 设置入口点（MSVC 自动选择 wmainCRTStartup）。
if(WIN32 AND NOT MSVC AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_link_options(subrec-asr PRIVATE -municode)
    target_link_options(subrec-asr-fakehost PRIVATE -municode)
endif()
endif()

# ---- 进程内引擎 DLL（capi/）----

function(subrec_add_asr_engine target)
    add_library(${target} SHARED
        capi/subrec_asr_capi.h capi/subrec_asr_capi.cpp
        capi/clause_rules.h capi/clause_rules.cpp
        capi/song_tracker.h capi/song_tracker.cpp
        capi/rolling_draft.h capi/rolling_draft.cpp capi/pcm_window.h
        src/asr_engine.cpp src/stream_engine.cpp
        src/engine_fake.cpp src/engine_fake_stream.cpp)
    set_target_properties(${target} PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF
        CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN YES)
    if(WIN32)
        set_target_properties(${target} PROPERTIES PREFIX "")
    endif()
    target_include_directories(${target} PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/capi"
        PRIVATE "${SUBREC_ASR_REPO_ROOT}" "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_compile_definitions(${target} PRIVATE SUBREC_ASR_CAPI_BUILD)
    target_link_libraries(${target} PRIVATE Threads::Threads)
endfunction()

subrec_add_asr_engine(subrec_asr_engine_fake)
target_compile_definitions(subrec_asr_engine_fake PRIVATE SUBREC_ASR_CAPI_FAKE=1)

if(SUBREC_ASR_WITH_SHERPA AND (MSVC OR NOT WIN32))
    subrec_add_asr_engine(subrec_asr_engine)
    target_sources(subrec_asr_engine PRIVATE src/engine_sherpa.cpp src/engine_sherpa_stream.cpp)
    target_compile_definitions(subrec_asr_engine PRIVATE SUBREC_ASR_HAS_SHERPA=1 SUBREC_ASR_CAPI_FAKE=0)
    target_include_directories(subrec_asr_engine PRIVATE "${SHERPA_ONNX_INCLUDE_DIR}")
    target_link_libraries(subrec_asr_engine PRIVATE "${SHERPA_ONNX_C_API_LIBRARY}")
    if(NOT WIN32)
        target_link_libraries(subrec_asr_engine PRIVATE ${CMAKE_DL_LIBS})
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND SHERPA_ONNX_RUNTIME_LIBRARY)
            target_link_libraries(subrec_asr_engine PRIVATE "${SHERPA_ONNX_RUNTIME_LIBRARY}")
        endif()
    endif()
endif()

# ---- 测试（tests/asr_host，工作包 C）----
# 独立构建（cmake -S tools/asr_host）默认开启：build-asr 里直接 ctest；
# 仓库内构建（顶层 -DSUBREC_BUILD_SUBTITLE=ON 时随 subtitle/ 挂入）默认跟随顶层的测试开关
# （CI build/ci-tests 用 SUBREC_BUILD_LIFECYCLE_TESTS=ON，不 include(CTest)，BUILD_TESTING 未定义）：
# 开启时 tests/asr_host 按 SubRecTests 规则登记 ci 标签并进入 subrec_tests 依赖
# （cmake/SubRecTests.cmake 的 subrec_configure_tests 追加 SUBREC_TEST_TARGETS）。
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(SUBREC_ASR_TESTS_DEFAULT ON)
elseif(SUBREC_BUILD_LIFECYCLE_TESTS OR BUILD_TESTING)
    set(SUBREC_ASR_TESTS_DEFAULT ON)
else()
    set(SUBREC_ASR_TESTS_DEFAULT OFF)
endif()
option(SUBREC_ASR_BUILD_TESTS "Build tests/asr_host (ctest from the standalone tools/asr_host build)"
       ${SUBREC_ASR_TESTS_DEFAULT})
if(SUBREC_ASR_BUILD_TESTS)
    enable_testing()
    add_subdirectory("${SUBREC_ASR_REPO_ROOT}/tests/asr_host" "${CMAKE_CURRENT_BINARY_DIR}/asr_host_tests")
endif()
