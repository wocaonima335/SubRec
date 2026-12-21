# SubRec OBS 对齐版架构设计方案（预留 SubRec 独有扩展接口）

> 基线：`/workspace/claude-run/work/SubRec_t22`，分支 `ai-subtitle-stream-t22`，HEAD `7e33d58a47e191c116c4a8e7b0a6fc5bd6015e32`（只读核查）
> 用户方向原话：「重新设计，尽量与obs保持一致，后期再测试验证obs的短板，先留出独有的接口」

## 第 0 节：执行摘要与核心结论

**一句话结论**：把实时字幕从“子进程 + spool 文件 + JSON 行协议 + L0–L4 降级 + 视频丢帧证据链”改为 **OBS 插件式的同进程模型**：录制音频线程无锁拷贝进环形缓冲 → 后台低优先级线程重采样、喂给**运行时动态加载的 MSVC C-ABI 引擎 DLL** → 跟不上就丢旧音频追最新；同时留出 4 个 SubRec 独有接口，待 PC3 测出 OBS 短板后按指标激活。

**0.1 构建链可行性判断与推荐方案（第 1 节）**
- 真实边界：主程序 = Qt 6.8.0 + **MinGW 13.1**（`.github/workflows/windows-build.yml:22,64,176-191`）；sherpa-onnx v2.0.2 / ONNX Runtime 1.28.2 = **MSVC /MT**（`tools/asr_host/CMakeLists.txt:25-30`、`windows-build.yml:678-681,721-725`、`packaging/asr/manifest.json:6,21-31,85-88`）。C++ ABI/CRT 不通；但 `sherpa-onnx-c-api.dll` 只导入 `onnxruntime.dll`+`KERNEL32.dll`（`manifest.json:89-93`），**纯 C ABI 可以安全跨越**。
- 方案 1（直接链接）：静态链接**不可行**；导入库可链但会让正式包（不带 `asr/`，`windows-build.yml:13-14`）启动即缺 DLL，且无异常收口 → **排除**。
- **方案 2（推荐）**：新增自有 **`subrec_asr_engine.dll`**（MSVC /MT，源码 `tools/asr_host/capi/`，复用现有 `engine_sherpa*.cpp`），只导出纯 C 函数；appSubRec 用 `LoadLibraryExW(..., LOAD_WITH_ALTERED_SEARCH_PATH)` 加载；谁分配谁释放、结果拷入调用方缓冲、异常在 DLL 内收口；错误码直接复用已有 `EngineRuntimeMissing=301 / EngineSymbolMissing=302`。CI 只需在现有 `asr-msvc` job 多构建一个目标、在 MinGW job 加一个假引擎 DLL 测试。
- 方案 3（极简子进程壳）：可行，但与 OBS 不一致 → 作为**预留后端**；且将来子进程壳**加载同一个 DLL**，切换只改工厂选择。

**0.2 与 OBS 对齐的核心机制（第 2 节）**
1. 音频回调只拷贝：**复用**现有 `FFAEncoderThread → AudioTap::push`（wait-free、无锁、不分配，`subtitle/tap/audio_tap.h:5-11`）。
2. 单个后台低优先级 `LiveAsrWorker` 线程取代 `IngestWorker → PcmSpool → SubtitleJobRunner → AsrHostClient → 子进程` 五层链路。
3. 彻底删除视频丢帧证据链（`recording_health.*`、`FFVEncoderThread::publishHealth`、`FFRecorder::subtitleHealth*`、`main.cpp:1142-1148`）与 L0–L4 状态机（`degrade_controller.*`），状态只剩 Live/Failed（新链路从第一天起不使用它们；源码删除在 P5 经书面解冻后执行）。
4. 过载只看自身积压：`lag > 8 s` 丢弃最旧音频只留 2 s，并打硬边界防跨断点拼句。
5. 时间轴沿用“tap 48k 样本号 = mp4 时间轴”（`thread/ffaencoderthread.cpp:194-198,340`）。

**0.3 预留的 SubRec 独有接口（第 2.2 / 4 节）**

| 接口 | 第一版 | 激活后 |
|---|---|---|
| `IAsrBackend`（执行/隔离边界） | `InProcessDllBackend` | `ChildProcessBackend` + Job Object + 轻量 watchdog |
| `IAudioArchiveSink`（音频落盘） | `NullAudioArchiveSink` | `WavArchiveSink`（由 `PcmSpool` 改造） |
| `IOfflineSubtitleFinalizer`（离线终稿） | `NullOfflineSubtitleFinalizer` | 对丢旧区间/全篇离线补跑 |
| `ITimelineMapper`（暂停/恢复映射） | `PauseTimelineMapper`（**第一版即启用**） | 偏移/漂移校正 |

**0.4 核心类增删改统计（第 3 节，共 67 项）**：复用 **22**、改造 **9**、新增 **18**、暂封存 **13**、删除 **5**。产品代码新增约 2.4k 行、改造约 0.6k 行；P5 删除约 1.9k 行、封存约 5.2k 行；测试新增约 1.9k 行、P5 删除约 3.3k 行。

**0.5 分阶段 AI 开发总工时（第 6 节）**：P0 1.5 h → P1 10 h → P2 12 h → P3 12 h → P4 7 h → P5 6 h → P6 6 h，合计 **54.5 h**，含 30 % 余量 **≈ 71 h**；关键路径 P1–P4 约 41 h。P1–P4 只新增、不删除（新旧链路并存，187 项伪流式回归清单持续有效），P5 删除需书面解冻。

**0.6 待用户拍板的关键决策（第 7 节速览）**

| # | 决策 | 推荐 |
|---|---|---|
| D1 | 执行形态：自有封装 DLL / 直接加载 sherpa C API / 子进程壳 | **自有封装 DLL** |
| D2 | 新旧并存到 PC3 测完再删 / 立即删除 / 永久保留 legacy | **并存，测完再批 P5** |
| D3 | `asr/` 第一版带 DLL+exe、正式包仍不带 `asr/` | **是** |
| D4 | UI 冻结属性全部保留（degradeLevel 只取 0/4，restoreLive 空操作） | **保留** |
| D5 | 实时显示：DLL 支持流式草稿但默认关闭；丢旧初值 8 s/2 s | **是** |

---

## 第 1 节：构建链真实可行性核查（重中之重）

> 本节所有结论均来自对 SubRec_t22 的只读核查。行号以 HEAD `7e33d58` 为准。

### 1.1 工具链 / CRT / C++ ABI 的真实边界（证据表）

| # | 事实 | 证据（路径:行号） |
|---|---|---|
| E1 | 主程序 appSubRec 使用 **Qt 6.8.0 + MinGW 13.1（GCC，libstdc++，`win64_mingw`）+ Ninja** | `.github/workflows/windows-build.yml:22`（注释“Qt 6.8.0 + MinGW 13.1 + Ninja”）、`:64`（`QT_VERSION: '6.8.0'`）、`:176-185`（`jurplel/install-qt-action@v4`，`arch: win64_mingw`，`tools: 'tools_mingw1310'`）、`:187-191`（把 `mingw1310_64\bin` 加进 PATH）；`CMakePresets.json:10`（`windows-mingw-release`） |
| E2 | 主程序随包复制 MinGW 运行时 `libstdc++-6.dll / libgcc_s_seh-1.dll / libwinpthread-1.dll` | `CMakeLists.txt:260-283`（`if(WIN32 AND MINGW)` POST_BUILD 复制）、`:296-300`（install） |
| E3 | FFmpeg 也是 MinGW-w64 交叉编译（GCC 14 posix） | `windows-build.yml:16-21,81,97,119-120` |
| E4 | 识别宿主 subrec-asr 的**发布版**用 **MSVC x64 + 静态 CRT `/MT`**（决策 D12），与 sherpa-onnx 包一致 | `tools/asr_host/CMakeLists.txt:25-30`（`CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"`）；CI `windows-build.yml:678-681`（`ilammy/msvc-dev-cmd@v1`）、`:721-725`（`-DSUBREC_ASR_WITH_SHERPA=ON ... -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded`）；`packaging/asr/manifest.json:6`（`"MSVC x64 Release, static CRT /MT (D12)"`） |
| E5 | sherpa-onnx 依赖 = 官方 **v2.0.2 `win-x64-shared-MT-Release-no-tts`** 包；ONNX Runtime **1.28.2** 随包 | `packaging/asr/manifest.json:21-31`（URL、SHA256）、`:85-88`（ORT 1.28.2） |
| E6 | **只使用 sherpa 的 C API**（`include/sherpa-onnx/c-api/c-api.h`），不使用 C++ API | `manifest.json:8`（`"C API only"`）、`:100-105`（`do_not_ship: sherpa-onnx-cxx-api.dll`）；`tools/asr_host/CMakeLists.txt:68-71`（`find_path ... sherpa-onnx/c-api/c-api.h`，`find_library ... sherpa-onnx-c-api`） |
| E7 | `sherpa-onnx-c-api.dll` 的 PE 导入**只有 `onnxruntime.dll` 与 `KERNEL32.dll`**（静态 CRT，未导入 MSVCP/VCRUNTIME/ucrt） | `manifest.json:89-93`（`pe_imports`） |
| E8 | 运行时只发 3 个 DLL：`sherpa-onnx-c-api.dll`、`onnxruntime.dll`、`onnxruntime_providers_shared.dll`，放在 `{app}\asr\` | `manifest.json:67-74`；`packaging/asr/assemble.py:25-29,42-43`；`packaging/asr/README.md:46-53` |
| E9 | 正式安装包 / 便携包**不含 `asr/` 与模型**；`asr-msvc` 失败不阻塞正式打包；只有 autotest 包合入 ASR | `windows-build.yml:13-14`、`:642-651`、`:842-875`（`autotest` job `needs: [build, asr-msvc]`） |
| E10 | 仓库内构建（`SUBREC_BUILD_SUBTITLE=ON`）用 **MinGW** 编译 `tools/asr_host`，只做编译检查，不链 sherpa | 顶层 `CMakeLists.txt:17-20,122-124`；`tools/asr_host/CMakeLists.txt:6-7,36`（`SUBREC_ASR_WITH_SHERPA` 默认 OFF）；CI `windows-build.yml:297-316`（构建 `subrec_asr_core subrec-asr subrec-asr-fakehost` 并检查 `--version` 输出 `protocol=2`） |
| E11 | 现有宿主内部已经用**函数指针表**调用 sherpa 流式 C API（`SherpaStreamApi`，`decltype(&SherpaOnnxCreateOnlineRecognizer)` 等 12 个函数） | `tools/asr_host/src/engine_sherpa_stream.h:18-31` |
| E12 | 已有错误码为“动态加载 DLL”预留：`EngineRuntimeMissing=301`（DLL 缺失/无法加载）、`EngineSymbolMissing=302`（缺 C API 符号） | `subtitle/subtitle_error.h`（3xx 段，`EngineRuntimeMissing = 301`、`EngineSymbolMissing = 302`） |
| E13 | 安装器升级清理已按目录通配 `{app}\asr\*.dll`、`*.exe`，`package.py` 对 `asr/` 做**白名单**校验 | `packaging/installer/SubRec.iss:78-80`；`packaging/installer/package.py:43-69`（`allowed = {"subrec-asr.exe", *pins["runtime"]["ship"], "silero_vad.onnx"}`，多余文件报 `Unexpected ASR payload entry`） |
| E14 | 子进程隔离相关代码：`AsrHostClient`（QProcess + Job Object + 行协议）、`JobLimits`（1.5 GB commit、CPU 硬帽）、`HostWatchdog`（心跳 5 s、解码超时、退避 1/2/4/8/16 s、毒段） | `subtitle/host/asr_host_client.h:8-19,47-64`；`subtitle/host/job_limits.h:10-37`；`subtitle/live/host_watchdog.h:5-21` |

**结论（ABI 边界）**：真正的“不兼容边界”是 **MinGW(libstdc++/GCC SEH 展开) ↔ MSVC(/MT 静态 CRT、MSVC STL、MSVC C++ EH)**。任何 **C++ 对象 / STL 容器 / 异常 / CRT 句柄（FILE*、malloc 指针）** 都不能跨越它；**纯 C 函数 + POD 结构 + 调用方自带缓冲区 + 由同一侧分配和释放** 可以安全跨越。sherpa 官方 C API（E6/E7）本身就满足这一点，这是方案 2 可行的根本依据。

### 1.2 三种执行方案逐项核查

#### 方案 1：纯同进程直接链接 sherpa-onnx（静态库 / 导入库）

| 子方案 | 真实可行性 | 证据与理由 |
|---|---|---|
| 1a. 静态链接 sherpa-onnx / onnxruntime 静态库进 appSubRec | **不可行** | 官方包是 MSVC 构建的 `shared-MT`（E5），没有 MinGW 可用的静态库；MSVC C++ 目标文件（MSVC 名字修饰、MSVC STL、`/MT` CRT）无法被 MinGW ld 正确链接；自行用 MinGW 从源码编 onnxruntime 1.28 官方不支持，CI 时长与维护成本不可接受 |
| 1b. 链接 `sherpa-onnx-c-api.lib` 导入库（load-time 依赖 DLL） | **技术上可行，但产品上不推荐** | C 符号无修饰，MinGW 能链接 MSVC 生成的 C 导入库/直接链 DLL；但 appSubRec 将对 `sherpa-onnx-c-api.dll` 产生**启动期硬依赖**，而正式包恰恰**不带 `asr/`**（E9）→ 正式包启动即报“找不到 DLL”。必须再加 `/DELAYLOAD`（MinGW 不支持 MSVC 的 delay-load 机制）或把 3 个 DLL 塞到 exe 同目录并改正式包内容（违背 E9 的“ASR 可选”决定） |
| 共同风险 | 高 | sherpa C API 内部若抛出未捕获 C++ 异常 / SEH，会直接穿过 `extern "C"` 进入 MinGW 栈帧（两套 EH 不互通）→ 进程终止；没有任何“隔离层”可以挂接 try/catch |

**构建/CI 改动成本**：1b 需改顶层 `CMakeLists.txt:211-214`（appSubRec 链接）、CI build job 下载 sherpa 包（目前只有 asr-msvc job 下载，`windows-build.yml:686-715`）、正式包改动；**风险高，排除**。

#### 方案 2：同进程动态加载 C-API DLL（推荐）

**形态**：新增一个 **MSVC `/MT` 编译的 SubRec 自有薄封装 DLL：`subrec_asr_engine.dll`**（源码放 `tools/asr_host/capi/`，复用 `tools/asr_host/src/engine_sherpa.cpp`、`engine_sherpa_stream.cpp` 的现有引擎/VAD 实现），对外只导出**纯 C ABI**；appSubRec（MinGW）在识别开启时用 `LoadLibraryExW` / `QLibrary` 从 `{app}\asr\` 加载它。这与 OBS 插件模型（`obs-module` 以 C ABI `obs_module_load` 等导出、由主程序运行时 `os_dlopen` 加载）同构。

> 为什么不直接 `LoadLibrary("sherpa-onnx-c-api.dll")`？它也是纯 C ABI（E7），**技术上可直接加载**，但：① sherpa C API 不保证不泄漏 C++ 异常；② 结构体随 sherpa 版本增字段（`SherpaOnnxOfflineRecognizerConfig` 等），主程序直接依赖其布局会把 sherpa 版本升级变成主程序 ABI 变更；③ 现有 VAD 切段、SenseVoice 结果拷贝、流式端点规则全在 MSVC 侧代码里（`engine_sherpa.cpp` 394 行、`engine_sherpa_stream.cpp` 200 行），封装 DLL 可整体复用。因此**推荐自有封装 DLL**；“直接加载 sherpa C API”作为备选（决策点 D1-B）。

**(a) 需要导出的符号（草案，完整头文件见第 4.2 节）**

| 符号 | 作用 |
|---|---|
| `subrec_asr_get_api_version` | 返回 `SUBREC_ASR_CAPI_VERSION`（主程序加载后先校验，不符即 `EngineSymbolMissing`/302） |
| `subrec_asr_engine_create` / `subrec_asr_engine_destroy` | 按 `subrec_asr_config`（POD，含 `struct_size` 用于前后兼容）加载 VAD + 定稿模型 + 可选流式模型 |
| `subrec_asr_engine_accept` | 喂 16 kHz mono float，带首样本号 `first16k`（保持现有“16k 样本号 = 成片时间轴”约定，`subtitle_types.h:6`） |
| `subrec_asr_engine_mark_boundary` | 暂停/恢复的硬边界（对应现有 splice 语义），强制封口 |
| `subrec_asr_engine_poll` | 非阻塞取出一条结果（final / stream 草稿），写入**调用方提供**的 `subrec_asr_result` + 文本缓冲 |
| `subrec_asr_engine_flush` | 录制结束：VAD finish → 刷出剩余 final |
| `subrec_asr_engine_request_cancel` | 任意线程可调用，用于停止 / 析构时打断长解码 |
| `subrec_asr_last_error` | 线程局部的最近错误文本（复制到调用方缓冲） |
| `subrec_asr_set_log_callback` | 第三方库日志转发到 SubRec 日志（替代现在“stderr 限速转发”，`asr_host_client.h:16`） |

**(b) 内存分配与释放跨 CRT 边界约定**
1. **谁分配谁释放**：引擎句柄由 DLL 内 `new` 创建，只能由 `subrec_asr_engine_destroy` 释放；主程序绝不 `free/delete` DLL 返回的任何指针。
2. **结果零所有权转移**：`poll` 把文本 **拷贝进调用方缓冲**（`char *text, uint32_t textCapacity`，返回所需长度；不足返回 `SUBREC_ASR_E_BUFFER_TOO_SMALL` 且不出队），词时间戳同理拷入调用方 `subrec_asr_word[]`。DLL 内部的 `SherpaOnnxDestroyOfflineRecognizerResult` 等释放全部在 DLL 内完成（现有 `engine_sherpa.cpp:338-339` 已是此模式）。
3. **输入只借用**：`accept` 的 `const float *` 与 config 中的 `const char *` 路径（UTF-8）只在调用期间有效，DLL 需要长期保存的要自行拷贝（现有 `engine_sherpa.h:12` 注释已要求“字符串存活到 SherpaOnnxCreate* 调用”）。
4. **不跨边界传 CRT 对象**：无 `FILE*`、无 `std::string`、无 `errno`、无 `std::filesystem::path`；路径统一 UTF-8 `const char *`（DLL 内转宽字符，复用 `tests/asr_host/test_utf8_paths.cpp` 覆盖的路径处理经验）。
5. **结构体版本化**：所有入参结构首字段 `uint32_t struct_size`，DLL 只读取自己认识的前缀，新增字段只追加（与 `subtitle_types.h:9` “只追加字段”规则一致）。

**(c) 异常处理与线程安全边界**
1. 每个导出函数体在 DLL 内 `try { ... } catch (const std::bad_alloc&) { return SUBREC_ASR_E_OUT_OF_MEMORY; } catch (...) { return SUBREC_ASR_E_INTERNAL; }`，导出函数声明 `noexcept` 语义，**C++ 异常绝不穿越 DLL 边界**（与 `subtitle_error.h` 头注释“异常不得跨模块边界”一致）。
2. SEH（访问违例、非法指令 `0xC000001D`，对应现有 `HostWatchdog` 的 `kStatusIllegalInstruction` 处理）**同进程无法安全恢复**：第一版只在 DLL 加载阶段做 CPU 指令集预检（`IsProcessorFeaturePresent`，AVX2 等，与 `EngineCpuUnsupported=305` 对应），运行期 SEH 不吞（吞掉会留下损坏堆）——这正是“OBS 短板”之一，由第 6 节测试决定是否切子进程后端。
3. 线程模型：**一个引擎句柄只允许一个工作线程串行调用** `accept/poll/flush/mark_boundary`（与现有 `asr_engine.h:8` “引擎与 VAD 只在解码线程使用”一致）；`request_cancel` 与 `get_api_version`、`last_error` 可任意线程调用。ORT 线程数由 config `num_threads` 控制，第一版录制中固定 1（与 `LiveConfig::threadsWhileRecording` 默认 1 对齐，`subtitle_types.h:114`），使 ORT 在调用线程内计算，**继承工作线程的 BELOW_NORMAL 优先级**。
4. 加载与卸载：`LoadLibraryExW(<app>\asr\subrec_asr_engine.dll, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH)`，确保其依赖 `onnxruntime.dll` 从 `asr\` 目录解析，避免误加载 Windows 11 `System32\onnxruntime.dll`（Windows ML 自带的同名 DLL，版本不同）。**进程生命周期内不 `FreeLibrary`**（ORT 线程池/静态对象卸载不安全；OBS 也是退出时统一卸载模块）。

**(d) CI 与打包改动**

| 位置 | 改动 | 规模 |
|---|---|---|
| `tools/asr_host/CMakeLists.txt`（`:36-92` sherpa 查找逻辑复用） | 新增 `add_library(subrec_asr_engine SHARED capi/subrec_asr_capi.cpp ...)`，链接现有引擎源 + `SHERPA_ONNX_C_API_LIBRARY`；无 sherpa 时构建 `subrec_asr_engine_fake`（假引擎，供 MinGW 侧测试） | +40 行 |
| CI `asr-msvc` job `windows-build.yml:728-730` | `--target subrec-asr asr_host_tests` 追加 `subrec_asr_engine` 与 capi 测试 | 1 行 |
| CI `windows-build.yml:737-747` + `packaging/asr/assemble.py:42` | assemble 追加 `--engine-dll build/asr-msvc/subrec_asr_engine.dll` | ~10 行 |
| `packaging/asr/manifest.json:70-74`、`package.py:51,61` | `ship`/`allowed` 白名单加入 `subrec_asr_engine.dll`（第一版可保留 `subrec-asr.exe` 以兼容 E13 校验，见决策 D3） | ~6 行 |
| CI build job `windows-build.yml:297-303` | MinGW 构建 `subrec_asr_engine_fake`（共享库）并在 `build/ci-tests` 跑“同进程加载假引擎 DLL”测试，**验证 MinGW 主程序 ↔ C ABI DLL 边界**（MinGW 构建的 DLL 只用于测试，真实 MSVC DLL 在 asr-msvc job 测） | +3 行 |
| `autotest` job `windows-build.yml:868` | 必需文件清单追加 `subrec_asr_engine.dll` | 1 行 |
| 安装器 `SubRec.iss:78-80` | 已按 `asr\*.dll` 通配清理，**无需改动** | 0 |

**风险**：① 同进程崩溃/OOM 会带走录制（OBS 同款短板，留给第 6 节验证）；② 两份 CRT 堆共存（/MT DLL 一份 + MinGW msvcrt/ucrt 一份），只要遵守 (b) 无问题；③ ORT 在 MinGW 进程内的 TLS/线程池行为需 PC3 实测（第 6 节 T3）。

#### 方案 3：保留极简子进程壳

**形态**：保留 `subrec-asr.exe`，但砍掉 spool 文件尾随、`hello/load/open/append/splice/setLevel/pause/resume/refine` 等行协议（`subtitle/host/asr_protocol.cpp` 1398 行）与 L0–L4/毒段/重启预算，改为 **stdin 直接推 PCM 帧、stdout 回结果**。

| 维度 | 评估 |
|---|---|
| 可行性 | **可行**，CI/打包链路已存在（E4/E8/E10），改动最少 |
| 与 OBS 一致性 | **低**：OBS/obs-localvocal 均为同进程插件模型；用户方向是“尽量与 obs 保持一致” |
| 代码量 | 仍需保留 QProcess 管理、管道协议、进程启动失败处理、跨进程时间对齐，主程序侧难以降到 OBS 级简洁 |
| 价值 | 作为**预留的隔离后端**极有价值：一旦 PC3 证实同进程短板，可无痛切回 |

### 1.3 推荐结论与“第一版贴近 OBS、后期平滑切换”路线

**推荐：方案 2（自有 MSVC `/MT` 封装 DLL + 主程序运行时动态加载），并把执行位置抽象为 `IAsrBackend`。**

1. **第一版（贴近 OBS）**：`InProcessDllBackend` 在 appSubRec 进程内加载 `subrec_asr_engine.dll`，由后台低优先级 `LiveAsrWorker` 线程调用；无 spool、无 IPC、无看门狗、无 L0–L4。
2. **平滑切换的关键设计**：**同一个 `subrec_asr_engine.dll` 既能被主进程直接加载，也能被未来的极简子进程壳加载**。将来的 `ChildProcessBackend` = 主进程侧实现同一个 `IAsrBackend` + 子进程壳（复用 `tools/asr_host` 的 `parent_watch.cpp`、Job Object 逻辑）内部 `LoadLibrary` 同一个 DLL，转发同一组 C 调用。引擎代码只有一份，切换只改 `AsrBackendFactory` 的选择（设置项 `asr/executor=inproc|child`）。
3. **构建链增量最小**：MSVC 侧沿用 `asr-msvc` job 与已验证的 sherpa v2.0.2 包；MinGW 侧不引入任何 sherpa 头文件或库，只包含 SubRec 自有的 `subrec_asr_capi.h`（纯 C）。
4. **兜底**：若 PC3 发现 ORT 与 MinGW 进程存在不可调和问题（概率低，C ABI 已隔离 CRT），直接把 factory 默认值切到 `child`，主程序其余代码不变。

---

## 第 2 节：与 OBS（及 obs-localvocal）架构的逐项对齐 + 预留的 SubRec 独有接口

> 说明：OBS / obs-localvocal 的对照基于其公开架构的通用模式（音频回调拷贝 → 环形缓冲 → 独立线程 VAD + 识别 → 字幕输出），本次核查环境无网络，**不对其内部具体行号作断言**；SubRec 侧全部给出真实路径。

### 2.1 逐项对齐表

| # | OBS / obs-localvocal 模式 | SubRec_t22 现状（证据） | OBS 对齐版设计 |
|---|---|---|---|
| A1 | **音频主链路回调只做拷贝**：音频线程在回调里把 PCM 拷进环形缓冲后立刻返回，不做识别 | **已基本对齐**：`FFAEncoderThread` 在编码前调用 `pushAudioTapFrame` → `AudioTap::push`（`thread/ffaencoderthread.cpp:192-199,263-269,320-353`）；`AudioTap::push` wait-free、noexcept、不加锁不分配（`subtitle/tap/audio_tap.h:5-11`）；预分配 30 s 环（`audio_tap.h:33`） | **复用**生产者侧全部代码与 `push` 契约；`AudioTap` 仅追加消费者侧 API（积压查询 + 丢旧帧），生产者零改动 |
| A2 | **后台低优先级工作线程消费**：独立线程从缓冲取数据、重采样到 16 kHz、VAD、识别 | 消费链路被拆成 **3 层 + 跨进程**：`IngestWorker`(std::thread，`subtitle/audio/ingest_worker.h:5-12`) → `PcmSpool` WAV 文件（`pcm_spool.h:5-21`）→ `SubtitleJobRunner`("subtitle" QThread，`subtitle_job_runner.h:4-10`)节流 200 ms 发 append → `AsrHostClient` QProcess → 子进程 `SpoolTailReader` 尾随读文件 → `SegmentStateMachine` → 引擎 | 合并为 **1 个 `LiveAsrWorker`（std::thread，`THREAD_PRIORITY_BELOW_NORMAL`）**：`AudioTap::pop` → 补洞 → `MonoResampler16k`（复用）→ `IAsrBackend::accept` → `poll` 结果 → 以 Qt Queued 方式交给 GUI 侧 `SubtitleSession` |
| A3 | **同进程插件**：识别库作为插件 DLL 在 OBS 进程内运行 | 子进程 `subrec-asr.exe` + JSON 行协议 v2（`subtitle/host/asr_protocol.h`，`.cpp` 1398 行）+ Job Object（`job_limits.h`） | 同进程动态加载 `subrec_asr_engine.dll`（第 1 节方案 2）；子进程降级为预留后端 |
| A4 | **无录制健康证据链**：OBS 字幕插件不观察视频编码是否丢帧 | 存在完整视频丢帧证据链：`FFVEncoderThread::publishHealth` 采集 slot 事件（`thread/ffvencoderthread.cpp:89-109,210-218`）→ `RecordingEvidenceCollector`（`subtitle/live/recording_health.h:37-55`）→ `FFRecorder::subtitleHealthEvidence`（`recorder/ffrecoder.cpp:272-298`）→ `main.cpp:1142-1148` 1 Hz 定时器 → `SubtitleService::onRecorderHealth`（`subtitle_service.h:82,87`）→ `RecordingHealthWindow` → `DegradeController` 的 `rec` 迁移 | **彻底删除**：`recording_health.*`、`FFVEncoderThread` 中 `SUBREC_HAS_SUBTITLE` 包裹的 `publishHealth/healthEvidence/m_evidence`、`FFRecorder::subtitleHealth*`、`main.cpp` 健康定时器。视频侧的 `[VideoClock] slot_event` 诊断日志（`ffvencoderthread.cpp:219-229`，不受字幕宏控制）保留，属录制自身诊断 |
| A5 | **无多级降级状态机** | `DegradeController` L0–L4（`subtitle/live/degrade_controller.h:5-16`，lag/rtf/sysCpu/rec/streamLag 多阈值 + 迟滞 + 最小间隔）+ `HostWatchdog`（心跳/解码超时/重启预算/毒段，`host_watchdog.h:5-21`）+ L3 pause/restore（`subtitle_job_runner.h:41`、`subtitle_service.h:76`） | **删除 L0–L3 状态机**；只保留两种状态：`Live`（正常）与 `Failed`（引擎加载/运行失败）；UI 的 `degradeLevel` 属性第一版恒为 0 或 4（兼容现有 QML，见第 5 节） |
| A6 | **过载只看自身积压，跟不上就丢旧数据追最新** | 现 `AudioTap` 环满时**丢最新块**（`audio_tap.h:10-11`，`audio_tap.cpp:79-82`）；过载靠 L1/L2/L3 降级 + 录后补识别 | **消费者侧 drop-oldest**：`LiveAsrWorker` 每轮计算 `lag = tap 已写入样本 − 已送入引擎样本`；`lag > LagPolicy::maxLagMs`（默认 8000 ms）时丢弃 **16k 待识别队列**中最旧的音频、只保留最近 `keepMs`（默认 2000 ms）——丢弃发生在归档旁路之后，`IAudioArchiveSink` 仍拿到完整音频；同时向引擎 `mark_boundary`（防止跨断点拼句）、记录 `DroppedRange` 与 `lagDroppedSamples16k`。若消费者被长解码卡住导致 tap 积压超过容量 80%，再用追加的 `AudioTap::dropOldest(keepSamples)` 做应急丢旧。生产者侧“环满丢最新”保留为最后防线（SPSC 环生产者不能移动读指针） |
| A7 | **第一版结构精简** | `subtitle/` 57 个产品源文件（.h/.cpp/.inc，不含 m0_check，共 9478 行）+ `tools/asr_host/` 26 个源文件（4344 行） | 主链路新增约 2.4k 行、改造约 0.6k 行；删除约 1.9k 行（Phase 5，需批准）、暂封存约 5.2k 行（第 5.3 节量化） |
| A8 | 字幕时间轴 = 输出媒体时间轴 | **已对齐**：tap `pts48k` 由编码器 `apts` 换算（`ffaencoderthread.cpp:194-198`），暂停期间不推（`m_tapPaused`，`:340`），所以 tap 样本号 = mp4 音频时间轴；`subtitle_types.h:6` 约定“字幕毫秒 = tap 48k 样本号 / 48 = 16k 样本号 / 16” | 复用此约定；把分散在 `FFAEncoderThread` splice 队列（`:300-353`）、`PcmSpool::markSplice16k`、`SubtitleDocument::addHardBoundary` 的暂停边界语义收敛到**一个** `ITimelineMapper`（SubRec 独有，2.2.3） |

### 2.2 预留的 SubRec 独有扩展接口（第一版空实现 / 最薄默认）

| 接口 | 第一版默认实现 | 未来实现（激活条件见第 6.3 节） | 挂接点 |
|---|---|---|---|
| **`IAsrBackend`**（执行/隔离边界）+ `AsrBackendFactory` | `InProcessDllBackend`（同进程加载 `subrec_asr_engine.dll`）；测试用 `FakeAsrBackend` | `ChildProcessBackend`：极简子进程壳 + Job Object（复用 `job_limits.h` 的 `JobLimits::forLive`）+ 轻量 watchdog（复用 `HostWatchdog` 的心跳/退避子集） | `LiveAsrWorker` 只依赖 `IAsrBackend`；factory 按设置 `asr/executor` 选择 |
| **`IAudioArchiveSink`**（独立音频落盘） | `NullAudioArchiveSink`（全部空操作，`enabled()==false`） | `WavArchiveSink`：由 `PcmSpool`（`subtitle/audio/pcm_spool.h`）改造，在 `LiveAsrWorker` 重采样后**旁路写 16k WAV**；不参与实时识别 | `LiveAsrWorker` 每批 16k 样本调用 `append`；因丢旧帧而跳过的音频**仍会写入**归档（归档在 drop 之前取数），保证离线兜底完整 |
| **`IOfflineSubtitleFinalizer`**（停录后离线补跑终稿） | `NullOfflineSubtitleFinalizer`（`accepts()==false`，直接用实时结果定稿） | `ArchiveRefineFinalizer`：停录后对归档 WAV 中“缺漏区间”（`droppedRanges`）或全篇重跑，替换对应 cue；可复用 `RefineScheduler` 思路（`subtitle/service/refine_scheduler.h`） | `SubtitleSession::onRecordingEnded` 先写实时 `.srt`，再询问 finalizer |
| **`ITimelineMapper`**（暂停/恢复时间戳映射，最小独有接口，第一版即启用） | `PauseTimelineMapper`：录制时间轴 = tap pts48k（已去除暂停段），记录每次暂停点作为硬边界，提供 `toOutputMs(pts48k)` 与 `boundariesMs()` | 若以后改用墙钟采集（如独立音频设备时钟），在此实现漂移/偏移校正 | `FFAEncoderThread` 的 splice 结果 → `AudioTap` 块 `splice` 标志 → `LiveAsrWorker` → mapper；`CueBuilder::buildCues` 的 `hardBoundariesMs` 参数（`subtitle/core/cue_builder.h:19-20`）直接取 `mapper.boundariesMs()` |

**设计原则**：四个接口都由 `SubtitleSessionDeps`（依赖注入结构）一次性传入；第一版只有 `ITimelineMapper` 是“真实现”，其余三个是空实现或单实现，**不引入任何运行时分支开销与状态机**。

---

## 第 3 节：核心类清单与职责（可直接用于画设计类图）

处置图例：**复用**＝不改或只改调用点；**改造**＝改实现或只追加接口；**新增**；**暂封存**＝源码保留、可继续编译与回归，但不进入第一版运行链路；**删除**。
新增目录约定：主程序侧新代码放 `subtitle/runtime/`（新 CMake 目标 `subtitle_runtime`，纯 C++17 + Win32，无 Qt）；DLL 侧放 `tools/asr_host/capi/`。

### 3.1 录制主链路（subtitle/ 之外）

| # | 类 / 单元 | 模块 | 文件 | 核心职责 | 关键依赖 / 协作 | 处置 |
|---|---|---|---|---|---|---|
| R1 | `FFAEncoderThread` | thread | `thread/ffaencoderthread.h:30-90`、`.cpp:15-353` | 音频编码线程；编码前把帧（借用平面、不分配）推入 `AudioTap`；按 `requestSpliceAt` 在暂停/恢复处打 splice | `AudioTap::push/markSplice/finish`；`CaptureScheduler::pause/resume` | 复用 |
| R2 | `CaptureScheduler` | recorder | `recorder/capture_scheduler.h:41-43,106-109`、`.cpp:167-200,256-310` | 录制生命周期；调用 `RecordingAudioHook::beginRecording/endRecording`；暂停/恢复时换算 `pts48k` 发 splice | `RecordingAudioHook`、`FFAEncoderThread` | 复用 |
| R3 | `CaptureSession` | recorder | `recorder/capture_session.h:27-28,57-58`、`.cpp:84-89,270-302` | 把 tap 交给音频编码线程、会话结束时清空 | `FFAEncoderThread::setAudioTap` | 复用 |
| R4 | `FFVEncoderThread` | thread | `thread/ffvencoderthread.h:6-7,40-43,80-85`、`.cpp:13,89-119,121,149,210-218` | 视频编码；**删除**其中 `SUBREC_HAS_SUBTITLE` 包裹的 `publishHealth/healthEvidence/m_evidence` 证据链 | 去掉对 `recording_health.h` 的 include | 改造 |
| R5 | `FFRecorder` | recorder | `recorder/ffrecorder.h:6-8,70-73`、`recorder/ffrecoder.cpp:10,272-298` | **删除** `subtitleHealth()/subtitleHealthEvidence()` | — | 改造 |
| R6 | `main.cpp` 字幕装配 | app | `main.cpp:1136-1151` | 删除 1 Hz `subtitleHealthTimer`；构造 `AsrBackendFactory` 注入 `SubtitleService` | `SubtitleService`、`ModelManager` | 改造 |

### 3.2 subtitle/ 现有模块

| # | 类 / 单元 | 模块 | 文件 | 核心职责 | 关键依赖 / 协作 | 处置 |
|---|---|---|---|---|---|---|
| R7 | `AudioTap` | tap | `subtitle/tap/audio_tap.h:30-74`、`.cpp` | SPSC 无锁环（48k mono）；**追加**消费者侧 `backlogSamples()`、`dropOldest(keepSamples)`、`Stats::droppedOldestSamples` | 生产者 R1，消费者 R47 | 改造（只追加） |
| R8 | `RecordingAudioHook` | tap | `subtitle/tap/recording_hook.h:96-101` | 录制侧 → 字幕侧唯一钩子 | R2 调用，R31 实现 | 复用 |
| R9 | `MonoResampler16k` | audio | `subtitle/audio/mono_resampler_16k.h:122-134` | 48k→16k FIR，样本号严格对应 | R47 使用 | 复用 |
| R10 | `IngestWorker` | audio | `subtitle/audio/ingest_worker.h:29-48` | tap→spool 写文件线程 | 被 R47 取代 | 删除 |
| R11 | `PcmSpool` | audio | `subtitle/audio/pcm_spool.h:79-105` | 16k WAV 追加写 + 发布提交点 | 未来 `WavArchiveSink` 的实现基础 | 暂封存 |
| R12 | `buildCues/resolveOverlaps` | core | `subtitle/core/cue_builder.h:19-22` | final→cue，不跨硬边界 | `hardBoundariesMs` 来自 R56 | 复用 |
| R13 | `formatSrt/writeFileAtomic/srtPathForMp4…` | core | `subtitle/core/subtitle_writers.h:38-56` | SRT/VTT/JSON 格式化、原子写、路径约定 | R19 | 复用 |
| R14 | `normalizeText` | core | `subtitle/core/text_normalizer.h:17-24` | 文本规范化 | R20 | 复用 |
| R15 | `isLikelyHallucination` | core | `subtitle/core/hallucination_filter.h:16-24` | 幻觉过滤 | R20 | 复用 |
| R16 | `applyGlossary/EventTags/ItnExtra` | core | `subtitle/core/glossary.h:15-25`、`event_tags.h`、`itn_extra.h` | 热词、事件标签、ITN | R20 | 复用 |
| R17 | `subtitle::diagnostic` | core | `subtitle/core/diagnostic_log.h:6-7` | 诊断日志 sink | 全局 | 复用 |
| R18 | `SubtitleDocument` | live | `subtitle/live/subtitle_merger.h:40-82` | 单录制的权威 cue 列表、硬边界、幂等 final | R19 | 复用 |
| R19 | `SubtitleMerger` | live | `subtitle/live/subtitle_merger.h:84-132` | `onFinal/onStream/onSplice` 汇入 Document，`flushPart/finalize` 写盘 | R18、R20、R21（构造依赖） | 复用（不再调用 `onPartial/onLevelChanged/onHostRestarted`） |
| R20 | `SentenceFixer` | live | `subtitle/live/sentence_fixer.h:29-50` | 句末修订、跨句合并 | R18 | 复用 |
| R21 | `LocalAgreement` | live | `subtitle/live/local_agreement.h:27-59` | 伪流式 partial 的 n-确认 | 仅因 `SubtitleMerger` 构造签名需要而保留编译 | 暂封存 |
| R22 | `DegradeController` | live | `subtitle/live/degrade_controller.h:37-87` | L0–L4 降级状态机 | — | 删除 |
| R23 | `RecordingEvidenceCollector` | live | `subtitle/live/recording_health.h:37-55` | 视频 slot 丢帧证据采集 | — | 删除 |
| R24 | `RecordingHealthWindow` | live | `subtitle/live/recording_health.h:69-80` | rec 证据资格判定 | — | 删除 |
| R25 | `HostWatchdog` | live | `subtitle/live/host_watchdog.h:31-69` | 子进程心跳/超时/退避/毒段 | 未来 R45 复用其心跳与退避子集 | 暂封存 |
| R26 | `AsrHostClient` | host | `subtitle/host/asr_host_client.h:39-89`、`.cpp` 325 行 | QProcess + JSON 行协议代理 | 未来 R45 参考 | 暂封存 |
| R27 | `AsrHostClientFactory/DefaultAsrHostClientFactory` | host | `subtitle/host/asr_host_client_factory.h:18-34` | 宿主创建工厂 | — | 暂封存 |
| R28 | `subtitle::proto`（协议 v2） | host | `subtitle/host/asr_protocol.h`、`.cpp` 1398 行 | 跨进程编解码 | `tools/asr_host` 共享 | 暂封存 |
| R29 | `JobLimits` | host | `subtitle/host/job_limits.h:10-37` | Job Object 限额 | 未来 R45 直接复用 | 暂封存 |
| R30 | `subtitle_metatypes` | host | `subtitle/host/subtitle_metatypes.h` | Qt 元类型注册 | 追加 `AsrResult` 等 | 改造（只追加） |
| R31 | `SubtitleService` | service | `subtitle/service/subtitle_service.h:30-94`、`.cpp` 398 行 | GUI 线程门面；实现 `RecordingAudioHook`；属性镜像 | 改为组合 R49；`onRecorderHealth`/`restoreLive` 第一版保留为空操作（见 D4） | 改造 |
| R32 | `SubtitleJobRunner` | service | `subtitle/service/subtitle_job_runner.h:21-52`、`.cpp` 890 行 | 多 Job FIFO、宿主重启、降级、节流 append | 被 R47+R49 取代 | 删除 |
| R33 | `RefineScheduler` | service | `subtitle/service/refine_scheduler.h:25-42` | M2 精修调度 | 未来 `IOfflineSubtitleFinalizer` 参考 | 暂封存 |
| R34 | `RunnerProgressDiagnostics/ServiceDiagnostics` | service | `subtitle/service/subtitle_diagnostics.h:11-35` | AutoTest 诊断快照 | 改为读取 R47 统计（lag、drop、rtf） | 改造 |
| R35 | `ModelManager` | models | `subtitle/models/model_manager.h:19` | 模型下载/许可/`engineRequestFor` | R43 把 `EngineRequest` 转成 C config | 复用 |
| R36 | `subtitle_types.h` | 顶层 | `subtitle/subtitle_types.h:22-204` | 共享 POD 类型 | 追加 `AsrResult`、`LagPolicy` 相关字段 | 改造（只追加） |
| R37 | `subtitle_error.h` | 顶层 | `subtitle/subtitle_error.h` | 错误码（已含 301/302/305） | 全局 | 复用 |
| R38 | `IClock/SteadyClock/ManualClock` | 顶层 | `subtitle/subtitle_clock.h:14-37` | 可注入时钟 | R47、R49 | 复用 |
| R39 | `SubtitleView` | ui | `ui/backend/subtitle_view.h/.cpp` | QML 属性转发 | 属性名不变 | 复用 |
| R40 | AutoTest 字幕场景 | capture | `capture/autotest_subtitle.h:84-91` | `record_seconds_subtitle_live` | 改读新诊断字段 | 改造 |

### 3.3 新增：主程序侧 `subtitle/runtime/` 与 service

| # | 类 / 接口 | 文件（新增） | 核心职责 | 关键依赖 / 协作 | 处置 |
|---|---|---|---|---|---|
| R41 | `IAsrBackend` | `subtitle/runtime/asr_backend.h` | 执行/隔离边界：`open/accept/markBoundary/poll/flush/requestCancel/close` | 被 R47 调用 | 新增 |
| R42 | `AsrBackendFactory` | `subtitle/runtime/asr_backend.h` | 按 `AsrExecutor{InProcess, ChildProcess, Fake}` 创建后端 | R31 注入 | 新增 |
| R43 | `InProcessDllBackend` | `subtitle/runtime/inprocess_dll_backend.h/.cpp` | 同进程调用 `subrec_asr_engine.dll`；`EngineRequest`→`subrec_asr_config` 转换；结果缓冲 | R44 | 新增 |
| R44 | `AsrEngineLibrary` | `subtitle/runtime/asr_engine_library.h/.cpp` | `LoadLibraryExW` + `GetProcAddress` 符号表 + 版本校验（301/302）；进程内单例，不卸载 | `tools/asr_host/capi/subrec_asr_capi.h` | 新增 |
| R45 | `ChildProcessBackend` | `subtitle/runtime/asr_backend.h`（工厂分支，第一版返回 `NotSupported`） | 预留：极简子进程壳 + Job Object + 轻量 watchdog | 将来复用 R25、R29 | 新增（预留桩） |
| R46 | `FakeAsrBackend` | `tests/subtitle_runtime/fake_asr_backend.h` | 测试双：可编程延迟/RTF/崩溃/文本 | R47 测试 | 新增（测试） |
| R47 | `LiveAsrWorker` | `subtitle/runtime/live_asr_worker.h/.cpp` | 低优先级 std::thread：pop→补洞→drop-oldest→重采样→archive 旁路→backend→poll→回调 | R7、R9、R41、R51、R55 | 新增 |
| R48 | `LagPolicy` | `subtitle/runtime/live_asr_worker.h` | `maxLagMs/keepMs/pollIntervalMs` | R47 | 新增 |
| R49 | `SubtitleSession` | `subtitle/service/subtitle_session.h/.cpp` | 单次录制会话（"subtitle" QThread）：接收 R47 结果→R19；节流 `.srt.part`；停录定稿；询问 R53 | R18–R20、R53、R55 | 新增 |
| R50 | `SubtitleSessionDeps` | `subtitle/service/subtitle_session.h` | 依赖注入结构（backend/archive/finalizer/timeline/clock） | R49 | 新增 |
| R51 | `IAudioArchiveSink` | `subtitle/runtime/audio_archive_sink.h` | 独立音频落盘扩展点 | R47 | 新增 |
| R52 | `NullAudioArchiveSink` | 同上 | 第一版默认空实现 | — | 新增 |
| R53 | `IOfflineSubtitleFinalizer` | `subtitle/runtime/offline_finalizer.h` | 停录后离线补跑终稿扩展点 | R49 | 新增 |
| R54 | `NullOfflineSubtitleFinalizer` | 同上 | 第一版默认空实现 | — | 新增 |
| R55 | `ITimelineMapper` | `subtitle/runtime/timeline_mapper.h` | 暂停/恢复时间戳映射 | R47、R49 | 新增 |
| R56 | `PauseTimelineMapper` | `subtitle/runtime/timeline_mapper.h/.cpp` | 第一版真实现：记录暂停边界，`toOutputMs`、`boundariesMs` | R12 | 新增 |

### 3.4 DLL 侧：`tools/asr_host/`

| # | 类 / 单元 | 文件 | 核心职责 | 关键依赖 / 协作 | 处置 |
|---|---|---|---|---|---|
| R57 | C ABI 导出头 | `tools/asr_host/capi/subrec_asr_capi.h`（新增） | 纯 C 导出声明（第 4.2 节） | 主程序 R44 与 DLL 共享 | 新增 |
| R58 | `CapiEngine` | `tools/asr_host/capi/subrec_asr_capi.cpp`（新增） | VAD 切段→SenseVoice 定稿；可选流式草稿；结果队列；异常收口 | R59–R62 | 新增 |
| R59 | `IAsrEngine/IVad/IStreamEngine` | `tools/asr_host/src/asr_engine.h:25-95` | 引擎内部接口 | R58 | 复用 |
| R60 | `SherpaAsrEngine` + Silero VAD | `tools/asr_host/src/engine_sherpa.h:26-50`、`.cpp` 394 行 | SenseVoice 离线识别 + VAD | sherpa C API | 复用 |
| R61 | `SherpaStreamEngine` | `tools/asr_host/src/engine_sherpa_stream.h:33-53`、`.cpp` 200 行 | 流式草稿（paraformer bilingual，G1 决议） | `SherpaStreamApi` 函数表 | 复用 |
| R62 | `FakeAsrEngine/FakeStreamEngine` | `tools/asr_host/src/engine_fake*.{h,cpp}` | 无模型假引擎（构建 `subrec_asr_engine_fake`） | R58 | 复用 |
| R63 | `HostRuntime` | `tools/asr_host/src/host_runtime.{h,cpp}`（1247 行） | 子进程主循环、partial 调度、B1 隔离 | — | 暂封存 |
| R64 | `SegmentStateMachine` | `tools/asr_host/src/segment_state_machine.cpp` | 段状态机、R1 预算 | — | 暂封存 |
| R65 | `SpoolTailReader` | `tools/asr_host/src/spool_tail_reader.cpp` | 尾随读取 spool | — | 暂封存 |
| R66 | `protocol_io/stream_channel/parent_watch/host_options/main` | `tools/asr_host/src/*.cpp` | 子进程 IO、父进程看门、参数 | 未来子进程壳复用 `parent_watch` | 暂封存 |
| R67 | `subrec-asr-fakehost` | `tools/asr_host/fake_host/*` | 脚本回放假宿主 | — | 暂封存 |

### 3.5 处置统计

| 处置 | 数量 | 编号 |
|---|---|---|
| 复用 | **22** | R1 R2 R3 R8 R9 R12–R20 R35 R37 R38 R39 R59–R62 |
| 改造 | **9** | R4 R5 R6 R7 R30 R31 R34 R36 R40 |
| 新增 | **18**（含 1 个预留桩、1 个测试双、C 导出头） | R41–R58 |
| 暂封存 | **13** | R11 R21 R25–R29 R33 R63–R67 |
| 删除 | **5** | R10 R22 R23 R24 R32 |
| 合计 | **67** | |

### 3.6 类关系速写（供画类图）

```
FFAEncoderThread ──push/markSplice──▶ AudioTap ◀──pop/dropOldest── LiveAsrWorker ──▶ IAsrBackend
   ▲ requestSpliceAt                                   │  │  │                ├─ InProcessDllBackend ─▶ AsrEngineLibrary ─▶ subrec_asr_engine.dll ─▶ CapiEngine ─▶ SherpaAsrEngine / SherpaStreamEngine
CaptureScheduler ──RecordingAudioHook──▶ SubtitleService │  │  │                ├─ ChildProcessBackend（预留）
                                           │ owns        │  │  │                └─ FakeAsrBackend（测试）
                                           ▼             │  │  └─▶ IAudioArchiveSink（Null / 未来 WavArchiveSink←PcmSpool）
                                      SubtitleSession ◀──┘  └────▶ ITimelineMapper（PauseTimelineMapper）
                                           │ results (Qt Queued)
                                           ├─▶ SubtitleMerger ─▶ SubtitleDocument / SentenceFixer / CueBuilder / writers
                                           └─▶ IOfflineSubtitleFinalizer（Null / 未来 ArchiveRefineFinalizer）
```

---

## 第 4 节：关键 C++ 接口定义草案

命名与风格依据：`#pragma once` + 头部中文职责/线程注释（如 `subtitle/tap/audio_tap.h:1-22`）；命名空间 `subtitle`；成员 `m_` 前缀；跨模块失败一律返回 `subtitle::Status`（`subtitle_error.h:203-210`，`Status::success()` / `Status::error(code, msg)` / `ok()`），异常不跨模块；样本号后缀 `16k/48k`、区间半开（`subtitle_types.h:6-7`）。
**注意**：`subtitle/m0_check/CMakeLists.txt:5-7` 对 `subtitle/*.h` 做 `GLOB_RECURSE` 自洽检查，新头文件会自动纳入；含 Qt 的新头（`subtitle_session.h`）需加入同文件 `:9-16` 的 Qt 列表。

### 4.1 音频旁路：`AudioTap` 追加 API（只追加，生产者契约不变）

```cpp
// subtitle/tap/audio_tap.h —— 在现有 class AudioTap 的「消费者」段之后追加（M0 冻结头，需解冻批准，见 5.2）
    // ---- OBS 对齐版追加（消费者线程 = LiveAsrWorker）----
    // 已被 push 接收、尚未 pop/release 的 48 kHz 样本数（含未出队的块）。只读原子量，wait-free。
    int64_t backlogSamples() const noexcept;
    // 应急丢旧：只保留最近 keepSamples 个 48 kHz 样本，其余整块丢弃并 release；返回丢弃样本数。
    // 下一个被 pop 的块带 Block::splice = true（作为硬边界，避免引擎跨断点拼句）。只在消费者线程调用。
    int64_t dropOldest(int64_t keepSamples) noexcept;

    struct Stats {   // 现有字段不变，只追加
        uint64_t pushed = 0, droppedBlocks = 0, droppedSamples = 0, formatRejects = 0, maxPushNs = 0;
        uint64_t splices = 0;
        uint64_t droppedOldestSamples = 0, dropOldestEvents = 0;   // 追加：消费者侧丢旧
    };
```

> 主丢旧发生在 `LiveAsrWorker` 的 16k 待识别队列（归档之后，保证 `IAudioArchiveSink` 拿到完整音频）；`AudioTap::dropOldest` 只在 tap 积压超过容量 80%（消费者被长解码卡住）时作为应急路径。

### 4.2 执行后端：`IAsrBackend`（主程序侧）

```cpp
#pragma once
// OBS 对齐版：识别执行 / 隔离边界 IAsrBackend（SubRec 独有扩展点 1）。CMake 目标 subtitle_runtime（纯 C++17，无 Qt）。
//
// - 第一版 InProcessDllBackend：同进程动态加载 {app}/asr/subrec_asr_engine.dll（MSVC /MT，纯 C ABI），贴近 OBS 插件模型。
// - 预留 ChildProcessBackend：极简子进程壳加载同一个 DLL，+ Job Object（subtitle/host/job_limits.h）+ 轻量 watchdog。
// - 线程：除 requestCancel 外，所有方法只在 LiveAsrWorker 线程串行调用；requestCancel 任意线程。
// - accept 可能在内部同步完成 VAD 封口与定稿解码（耗时 = 该段解码时间），调用方据此统计 RTF。

#include "subtitle/subtitle_error.h"
#include "subtitle/subtitle_types.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace subtitle {

enum class AsrExecutor { InProcess, ChildProcess, Fake };

enum class AsrResultKind { Final, Stream };

struct AsrResult {                          // 后端 → 会话；时间一律为录制时间轴（16k 样本号 / 绝对毫秒）
    AsrResultKind kind = AsrResultKind::Final;
    int64_t begin16k = 0, end16k = 0;       // Stream 时 end16k = 已识别到的位置
    std::string text, language, emotion, event;   // UTF-8
    std::vector<Word> words;                // 绝对毫秒
    int64_t utt = 0;                        // Stream：句序号
    bool endpoint = false;                  // Stream：本句结束
    bool forcedCut = false;                 // Final：由边界/最大段长强制封口
    float decodeMs = 0.f;
};

struct AsrBackendInfo {
    std::string executor;                   // "inproc" | "child" | "fake"
    std::string backendUsed;                // "cpu" | ...
    std::string engineVersion;              // DLL 报告的版本串
    uint32_t capiVersion = 0;
};

class IAsrBackend {
public:
    virtual ~IAsrBackend() = default;
    virtual Status open(const EngineRequest &, AsrBackendInfo *info) = 0;          // 加载模型；失败码 301/302/303/305/310
    virtual Status accept(const float *pcm16k, size_t n, int64_t first16k) = 0;   // first16k 必须连续，跳变前先 markBoundary
    virtual Status markBoundary(int64_t at16k) = 0;                               // 暂停/恢复/丢旧：强制封口
    virtual Status poll(std::vector<AsrResult> &out) = 0;                         // 非阻塞，追加到 out
    virtual Status flush(std::vector<AsrResult> &out) = 0;                        // 录制结束：刷出剩余 final
    virtual void requestCancel() noexcept = 0;
    virtual void close() noexcept = 0;                                            // 幂等；析构时也会调用
};

class AsrBackendFactory {
public:
    virtual ~AsrBackendFactory() = default;
    virtual std::unique_ptr<IAsrBackend> create(AsrExecutor, Status *err) = 0;
};

// 生产实现：engineDir 默认 <appDir>/asr；ChildProcess 第一版返回 nullptr + NotSupported(104)。
class DefaultAsrBackendFactory final : public AsrBackendFactory {
public:
    explicit DefaultAsrBackendFactory(std::filesystem::path engineDir);
    std::unique_ptr<IAsrBackend> create(AsrExecutor, Status *err) override;

private:
    std::filesystem::path m_engineDir;
};

} // namespace subtitle
```

```cpp
#pragma once
// subtitle/runtime/asr_engine_library.h —— subrec_asr_engine.dll 的进程内加载器（单例，加载后不卸载）。
// - Windows：LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH)，依赖 onnxruntime.dll 从同目录解析，
//   避免命中 System32\onnxruntime.dll。其他平台 dlopen（仅测试）。
// - 失败结果缓存：DLL 缺失 → EngineRuntimeMissing(301)；缺符号或 capiVersion 不符 → EngineSymbolMissing(302)。
// - 线程：load 可在任意线程调用（内部 std::call_once 语义）；api() 在 load 成功后只读。

#include "subtitle/subtitle_error.h"
#include "tools/asr_host/capi/subrec_asr_capi.h"   // 纯 C 头；include 根 = 仓库根（与 subtitle_headers 一致）

#include <filesystem>
#include <mutex>

namespace subtitle {

class AsrEngineLibrary {
public:
    struct Api {
        subrec_asr_get_api_version_fn getApiVersion = nullptr;
        subrec_asr_set_log_callback_fn setLogCallback = nullptr;
        subrec_asr_engine_create_fn create = nullptr;
        subrec_asr_engine_destroy_fn destroy = nullptr;
        subrec_asr_engine_accept_fn accept = nullptr;
        subrec_asr_engine_mark_boundary_fn markBoundary = nullptr;
        subrec_asr_engine_poll_fn poll = nullptr;
        subrec_asr_engine_flush_fn flush = nullptr;
        subrec_asr_engine_request_cancel_fn requestCancel = nullptr;
        subrec_asr_last_error_fn lastError = nullptr;
    };

    static AsrEngineLibrary &instance();
    Status load(const std::filesystem::path &dll);
    bool loaded() const noexcept;
    const Api &api() const noexcept;

private:
    AsrEngineLibrary() = default;
    mutable std::mutex m_mutex;
    void *m_module = nullptr;                // HMODULE；故意不 FreeLibrary
    Api m_api;
    Status m_loadStatus = Status::error(ErrorCode::NotReady);
    bool m_attempted = false;
};

} // namespace subtitle
```

### 4.3 C 导出头草案：`tools/asr_host/capi/subrec_asr_capi.h`

```c
#ifndef SUBREC_ASR_CAPI_H
#define SUBREC_ASR_CAPI_H
/* subrec_asr_engine.dll 的纯 C ABI（OBS 对齐版）。
 * - DLL 用 MSVC x64 /MT 构建（与 sherpa-onnx v2.0.2 shared-MT 一致，manifest.json:6、:21-31）；主程序 MinGW 只 include 本头。
 * - 跨 CRT 约定：句柄由 DLL 分配、只由 subrec_asr_engine_destroy 释放；结果一律拷入调用方缓冲；
 *   入参指针只在调用期间借用；所有入/出参结构首字段 struct_size，只追加字段。
 * - 异常：每个导出函数在 DLL 内捕获全部 C++ 异常并转为状态码，绝不跨边界抛出。
 * - 线程：同一 engine 的 accept/mark_boundary/poll/flush 只能由一个线程串行调用；
 *   request_cancel、get_api_version、last_error 可任意线程调用（last_error 为线程局部）。
 * - 状态码数值 = subtitle::ErrorCode（subtitle/subtitle_error.h），9xxx 为本 ABI 专用。 */

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#  if defined(SUBREC_ASR_CAPI_BUILD)
#    define SUBREC_ASR_API __declspec(dllexport)
#  else
#    define SUBREC_ASR_API __declspec(dllimport)
#  endif
#  define SUBREC_ASR_CALL __cdecl
#else
#  define SUBREC_ASR_API __attribute__((visibility("default")))
#  define SUBREC_ASR_CALL
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define SUBREC_ASR_CAPI_VERSION 1u

typedef int32_t subrec_asr_status;
enum {
    SUBREC_ASR_OK = 0,
    SUBREC_ASR_E_INVALID_ARGUMENT = 101,
    SUBREC_ASR_E_CANCELLED = 102,
    SUBREC_ASR_E_OUT_OF_MEMORY = 105,
    SUBREC_ASR_E_INTERNAL = 106,
    SUBREC_ASR_E_NOT_READY = 107,
    SUBREC_ASR_E_ENGINE_LOAD_FAILED = 303,
    SUBREC_ASR_E_CPU_UNSUPPORTED = 305,
    SUBREC_ASR_E_RECOGNIZE_FAILED = 306,
    SUBREC_ASR_E_VAD_LOAD_FAILED = 310,
    SUBREC_ASR_E_BUFFER_TOO_SMALL = 9001   /* 结果未出队，按 *_length 扩容后重试 */
};

typedef enum subrec_asr_result_kind { SUBREC_ASR_RESULT_FINAL = 0, SUBREC_ASR_RESULT_STREAM = 1 } subrec_asr_result_kind;

typedef struct subrec_asr_engine subrec_asr_engine;   /* 不透明句柄 */

typedef struct subrec_asr_config {
    uint32_t struct_size;
    const char *model_dir_utf8;          /* SenseVoice 目录（tokens.txt + model.int8.onnx） */
    const char *vad_model_utf8;          /* silero_vad.onnx 全路径；NULL = DLL 同目录 */
    const char *language;                /* "zh" | "auto" | ... */
    int32_t num_threads;                 /* 录制中建议 1：ORT 在调用线程计算，继承 BELOW_NORMAL */
    float vad_threshold;
    int32_t vad_min_speech_ms, vad_min_silence_ms, vad_speech_pad_ms, vad_max_segment_ms;
    const char *stream_model_dir_utf8;   /* NULL = 关闭流式草稿 */
    const char *stream_kind;             /* "paraformer" | "zipformer2-ctc" | "transducer" */
    int32_t stream_rule1_ms, stream_rule2_ms, stream_rule3_ms;
} subrec_asr_config;

typedef struct subrec_asr_word {
    int64_t begin_ms, end_ms;            /* 录制时间轴绝对毫秒 */
    uint32_t text_offset, text_length;   /* 指向 subrec_asr_result::word_text */
    float prob;                          /* < 0 = 未提供 */
} subrec_asr_word;

typedef struct subrec_asr_result {       /* 缓冲区全部由调用方提供 */
    uint32_t struct_size;
    int32_t kind;                        /* subrec_asr_result_kind */
    int64_t begin16k, end16k;
    int64_t utt;
    int32_t endpoint, forced_cut;
    float decode_ms;
    char language[16], emotion[32], event[32];
    char *text;            uint32_t text_capacity;      uint32_t text_length;
    subrec_asr_word *words; uint32_t words_capacity;    uint32_t words_count;
    char *word_text;       uint32_t word_text_capacity; uint32_t word_text_length;
} subrec_asr_result;

typedef void (SUBREC_ASR_CALL *subrec_asr_log_fn)(int32_t level, const char *utf8, void *user);

SUBREC_ASR_API uint32_t SUBREC_ASR_CALL subrec_asr_get_api_version(void);
SUBREC_ASR_API void SUBREC_ASR_CALL subrec_asr_set_log_callback(subrec_asr_log_fn fn, void *user);
SUBREC_ASR_API subrec_asr_status SUBREC_ASR_CALL subrec_asr_engine_create(const subrec_asr_config *config,
                                                                         subrec_asr_engine **out);
SUBREC_ASR_API void SUBREC_ASR_CALL subrec_asr_engine_destroy(subrec_asr_engine *engine);
SUBREC_ASR_API subrec_asr_status SUBREC_ASR_CALL subrec_asr_engine_accept(subrec_asr_engine *engine,
                                                                         const float *pcm16k, size_t n,
                                                                         int64_t first16k);
SUBREC_ASR_API subrec_asr_status SUBREC_ASR_CALL subrec_asr_engine_mark_boundary(subrec_asr_engine *engine,
                                                                                int64_t at16k);
/* 非阻塞：*has_result = 1 表示已填充 out 并出队；0 表示当前无结果。 */
SUBREC_ASR_API subrec_asr_status SUBREC_ASR_CALL subrec_asr_engine_poll(subrec_asr_engine *engine,
                                                                       subrec_asr_result *out,
                                                                       int32_t *has_result);
SUBREC_ASR_API subrec_asr_status SUBREC_ASR_CALL subrec_asr_engine_flush(subrec_asr_engine *engine);
SUBREC_ASR_API void SUBREC_ASR_CALL subrec_asr_engine_request_cancel(subrec_asr_engine *engine);
/* 返回所需字节数（含结尾 0）；buf 可为 NULL。 */
SUBREC_ASR_API uint32_t SUBREC_ASR_CALL subrec_asr_last_error(char *buf, uint32_t capacity);

/* 供 GetProcAddress 使用的函数指针类型 */
typedef uint32_t (SUBREC_ASR_CALL *subrec_asr_get_api_version_fn)(void);
typedef void (SUBREC_ASR_CALL *subrec_asr_set_log_callback_fn)(subrec_asr_log_fn, void *);
typedef subrec_asr_status (SUBREC_ASR_CALL *subrec_asr_engine_create_fn)(const subrec_asr_config *, subrec_asr_engine **);
typedef void (SUBREC_ASR_CALL *subrec_asr_engine_destroy_fn)(subrec_asr_engine *);
typedef subrec_asr_status (SUBREC_ASR_CALL *subrec_asr_engine_accept_fn)(subrec_asr_engine *, const float *, size_t, int64_t);
typedef subrec_asr_status (SUBREC_ASR_CALL *subrec_asr_engine_mark_boundary_fn)(subrec_asr_engine *, int64_t);
typedef subrec_asr_status (SUBREC_ASR_CALL *subrec_asr_engine_poll_fn)(subrec_asr_engine *, subrec_asr_result *, int32_t *);
typedef subrec_asr_status (SUBREC_ASR_CALL *subrec_asr_engine_flush_fn)(subrec_asr_engine *);
typedef void (SUBREC_ASR_CALL *subrec_asr_engine_request_cancel_fn)(subrec_asr_engine *);
typedef uint32_t (SUBREC_ASR_CALL *subrec_asr_last_error_fn)(char *, uint32_t);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SUBREC_ASR_CAPI_H */
```

DLL 侧导出函数的统一收口模板（`tools/asr_host/capi/subrec_asr_capi.cpp`）：

```cpp
namespace {
template <class F>
subrec_asr_status guarded(F &&f) noexcept
{
    try {
        return f();
    } catch (const std::bad_alloc &) {
        setLastError("out of memory");
        return SUBREC_ASR_E_OUT_OF_MEMORY;
    } catch (const std::exception &e) {
        setLastError(e.what());
        return SUBREC_ASR_E_INTERNAL;
    } catch (...) {
        setLastError("unknown exception");
        return SUBREC_ASR_E_INTERNAL;
    }
}
} // namespace

extern "C" SUBREC_ASR_API subrec_asr_status SUBREC_ASR_CALL
subrec_asr_engine_accept(subrec_asr_engine *engine, const float *pcm16k, size_t n, int64_t first16k)
{
    return guarded([&] { return asCapi(engine)->accept(pcm16k, n, first16k); });   // CapiEngine：IVad + IAsrEngine + IStreamEngine
}
```

### 4.4 实时工作线程：`LiveAsrWorker`

```cpp
#pragma once
// OBS 对齐版：实时识别工作线程 LiveAsrWorker（取代 IngestWorker + SubtitleJobRunner + AsrHostClient 链路）。
// CMake 目标 subtitle_runtime（纯 C++17，std::thread；Windows 上把线程设为 THREAD_PRIORITY_BELOW_NORMAL）。
//
// 每轮：AudioTap::pop 全部可用块 → 按 pts48k 补零 → MonoResampler16k → IAudioArchiveSink::append（完整音频）
//      → 16k 待识别队列 → 若队列时长 > LagPolicy::maxLagMs：丢最旧、只留 keepMs，backend.markBoundary，记 DroppedRange
//      → IAsrBackend::accept（每次 ≤ feedChunkMs）→ poll → IAsrResultSink::onResults。
// 块带 splice → ITimelineMapper::onSplice + backend.markBoundary + sink.onBoundary。
// tap Eof → resampler flush → backend.flush → sink.onFinished；tap Aborted → 不 flush 直接结束。
// 后端返回错误 → sink.onFailed（一次），继续消费 tap 但不再识别（不反压录制）。
// 线程：构造 / start / requestStop / join / stats 由 SubtitleSession 所在线程调用；回调在 worker 线程发出。

#include "subtitle/runtime/asr_backend.h"
#include "subtitle/subtitle_clock.h"
#include "subtitle/subtitle_error.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <vector>

namespace subtitle {

class AudioTap;
class IAudioArchiveSink;
class ITimelineMapper;

struct LagPolicy {
    int maxLagMs = 8000;            // 待识别积压超过即丢旧（PC3 校准）
    int keepMs = 2000;              // 丢旧后保留最近音频
    int feedChunkMs = 200;          // 每次 accept 的最大块
    int idleSleepMs = 10;           // tap Empty 时休眠
    int tapEmergencyPercent = 80;   // tap 积压超过容量该比例 → AudioTap::dropOldest
};

struct DroppedRange { int64_t begin16k = 0, end16k = 0; };

struct LiveAsrStats {
    uint64_t blocks = 0, gapSamples = 0, splices = 0;
    uint64_t lagDropEvents = 0, lagDroppedSamples16k = 0, tapEmergencyDrops = 0;
    int64_t received16k = 0, fed16k = 0;
    double lagSec = 0, rtfEwma = 0;
};

class IAsrResultSink {
public:
    virtual ~IAsrResultSink() = default;
    virtual void onResults(std::vector<AsrResult> results) = 0;   // worker 线程；实现方自行 Queued 转投
    virtual void onBoundary(int64_t at16k) = 0;
    virtual void onDropped(DroppedRange range) = 0;
    virtual void onFailed(Status status) = 0;
    virtual void onFinished(int64_t total16k) = 0;
};

class LiveAsrWorker {
public:
    struct Deps {
        std::shared_ptr<AudioTap> tap;
        IAsrBackend *backend = nullptr;           // 归 SubtitleSession 所有
        IAudioArchiveSink *archive = nullptr;     // 第一版 NullAudioArchiveSink
        ITimelineMapper *timeline = nullptr;      // 第一版 PauseTimelineMapper
        IAsrResultSink *sink = nullptr;
        IClock *clock = nullptr;
        LagPolicy lag;
    };

    explicit LiveAsrWorker(Deps deps);
    ~LiveAsrWorker();                              // 未 join 时 requestStop + join
    LiveAsrWorker(const LiveAsrWorker &) = delete;
    LiveAsrWorker &operator=(const LiveAsrWorker &) = delete;

    Status start();
    void requestStop() noexcept;                   // 立即停止，同时 backend->requestCancel()
    bool join(std::chrono::milliseconds timeout);
    LiveAsrStats stats() const;                    // 任意线程，快照

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace subtitle
```

### 4.5 落盘 / 终稿扩展接口

```cpp
#pragma once
// SubRec 独有扩展点 2：独立音频落盘 IAudioArchiveSink。第一版 NullAudioArchiveSink（不落盘）。
// 未来 WavArchiveSink 由 subtitle/audio/pcm_spool.h 改造（16k s16 WAV、原子回填 RIFF）。
// 线程：begin/finish 在 SubtitleSession 线程；append/markBoundary 只在 LiveAsrWorker 线程。
// append 在丢旧之前调用，归档总是包含完整录制音频。写失败只记 lastError，不影响实时识别与录制。

#include "subtitle/subtitle_error.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>

namespace subtitle {

class IAudioArchiveSink {
public:
    virtual ~IAudioArchiveSink() = default;
    virtual bool enabled() const noexcept = 0;
    virtual Status begin(const std::filesystem::path &mp4) = 0;
    virtual Status append(const float *pcm16k, size_t n, int64_t first16k) = 0;
    virtual void markBoundary(int64_t at16k) noexcept = 0;
    virtual Status finish(bool keepFile) = 0;      // keepFile=false：录制失败或用户关闭归档 → 删除
    virtual std::filesystem::path path() const = 0;
    virtual Status lastError() const = 0;
};

class NullAudioArchiveSink final : public IAudioArchiveSink {
public:
    bool enabled() const noexcept override { return false; }
    Status begin(const std::filesystem::path &) override { return Status::success(); }
    Status append(const float *, size_t, int64_t) override { return Status::success(); }
    void markBoundary(int64_t) noexcept override {}
    Status finish(bool) override { return Status::success(); }
    std::filesystem::path path() const override { return {}; }
    Status lastError() const override { return Status::success(); }
};

} // namespace subtitle
```

```cpp
#pragma once
// SubRec 独有扩展点 3：停录后离线补跑终稿 IOfflineSubtitleFinalizer。第一版 NullOfflineSubtitleFinalizer。
// SubtitleSession 在实时结果写出 name.srt 之后调用 accepts()；为 true 时在后台线程 run()，
// 成功后由 SubtitleMerger::finalize 再次原子覆盖 name.srt（实时稿另存 name.live.srt，沿用 subtitle_writers.h 的路径约定）。

#include "subtitle/runtime/live_asr_worker.h"   // DroppedRange
#include "subtitle/subtitle_error.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <vector>

namespace subtitle {

class SubtitleDocument;

struct FinalizeContext {
    std::filesystem::path mp4, srt, archiveWav;  // archiveWav 为空 = 无归档
    std::vector<DroppedRange> dropped;           // 实时阶段因丢旧缺识别的区间
    std::vector<int64_t> boundaries16k;          // 暂停/恢复硬边界
    int64_t total16k = 0;
    bool mp4Finalized = false;
};

class IOfflineSubtitleFinalizer {
public:
    virtual ~IOfflineSubtitleFinalizer() = default;
    virtual bool accepts(const FinalizeContext &) const = 0;
    // 后台线程；cancel 置位时尽快返回 Cancelled(102)；只替换 dropped 区间或全篇，由实现决定。
    virtual Status run(const FinalizeContext &, SubtitleDocument &doc, const std::atomic<bool> &cancel) = 0;
};

class NullOfflineSubtitleFinalizer final : public IOfflineSubtitleFinalizer {
public:
    bool accepts(const FinalizeContext &) const override { return false; }
    Status run(const FinalizeContext &, SubtitleDocument &, const std::atomic<bool> &) override
    {
        return Status::error(ErrorCode::NotSupported);
    }
};

} // namespace subtitle
```

### 4.6 暂停 / 恢复时间戳映射

```cpp
#pragma once
// SubRec 独有扩展点 4（第一版即启用）：录制时间轴映射 ITimelineMapper。
// 事实基础：tap pts48k 由音频编码器 apts 换算（thread/ffaencoderthread.cpp:194-198），暂停期间不推帧（:340），
// 因此 tap 时间轴 = mp4 音频时间轴，PauseTimelineMapper 的偏移恒为 0，只负责记录暂停边界。
// 若未来音频来源改为独立时钟（不经编码器），在此实现偏移 / 漂移校正，调用方不变。
// 线程：只在 LiveAsrWorker 线程使用；边界通过 IAsrResultSink::onBoundary 交给 SubtitleSession。

#include <cstdint>
#include <vector>

namespace subtitle {

class ITimelineMapper {
public:
    virtual ~ITimelineMapper() = default;
    virtual void reset() noexcept = 0;
    virtual void onSplice(int64_t tap48k) = 0;                  // 块带 splice 或 spliceRequested 无新块
    virtual int64_t toOutput16k(int64_t tap48k) const noexcept = 0;
    virtual int64_t toOutputMs(int64_t tap48k) const noexcept = 0;
    virtual const std::vector<int64_t> &boundaries16k() const noexcept = 0;   // 升序
};

class PauseTimelineMapper final : public ITimelineMapper {
public:
    void reset() noexcept override { m_boundaries16k.clear(); m_offset48k = 0; }
    void onSplice(int64_t tap48k) override
    {
        const int64_t at16k = toOutput16k(tap48k);
        if (m_boundaries16k.empty() || m_boundaries16k.back() < at16k) m_boundaries16k.push_back(at16k);
    }
    int64_t toOutput16k(int64_t tap48k) const noexcept override { return (tap48k + m_offset48k) / 3; }
    int64_t toOutputMs(int64_t tap48k) const noexcept override { return (tap48k + m_offset48k) / 48; }
    const std::vector<int64_t> &boundaries16k() const noexcept override { return m_boundaries16k; }

private:
    std::vector<int64_t> m_boundaries16k;
    int64_t m_offset48k = 0;                                    // 第一版恒 0（见头注释）
};

} // namespace subtitle
```

### 4.7 会话：`SubtitleSession`（Qt，"subtitle" QThread）

```cpp
#pragma once
// OBS 对齐版：单次录制字幕会话。活在 SubtitleService 持有的 "subtitle" QThread（写盘不得在 GUI 线程，
// subtitle/core/subtitle_writers.h:13）。组合 LiveAsrWorker + SubtitleMerger/Document/SentenceFixer。
// 不再有 L0–L4、宿主重启、毒段；状态只有 Live / Finishing / Done / Failed。

#include "subtitle/runtime/asr_backend.h"
#include "subtitle/runtime/audio_archive_sink.h"
#include "subtitle/runtime/live_asr_worker.h"
#include "subtitle/runtime/offline_finalizer.h"
#include "subtitle/runtime/timeline_mapper.h"
#include "subtitle/subtitle_types.h"

#include <QObject>
#include <QString>

#include <memory>

struct SubtitleSessionDeps {
    std::unique_ptr<subtitle::IAsrBackend> backend;
    std::unique_ptr<subtitle::IAudioArchiveSink> archive = std::make_unique<subtitle::NullAudioArchiveSink>();
    std::unique_ptr<subtitle::IOfflineSubtitleFinalizer> finalizer = std::make_unique<subtitle::NullOfflineSubtitleFinalizer>();
    std::unique_ptr<subtitle::ITimelineMapper> timeline = std::make_unique<subtitle::PauseTimelineMapper>();
    subtitle::IClock *clock = nullptr;
    subtitle::LagPolicy lag;
};

class SubtitleSession : public QObject { Q_OBJECT
public:
    SubtitleSession(subtitle::JobId id, SubtitleSessionDeps deps, QObject *parent = nullptr);
    ~SubtitleSession() override;

public slots:
    void start(QString mp4, std::shared_ptr<subtitle::AudioTap> tap, subtitle::EngineRequest request,
               subtitle::CueConfig cue, subtitle::LiveConfig live);
    void endRecording(bool mp4Finalized);          // 投递后立即返回；tap Eof 后定稿
    void cancel();

signals:
    void stateChanged(subtitle::JobId id, QString state, double lagSeconds);
    void currentSplitChanged(subtitle::JobId id, QString confirmed, QString tentative);
    void finished(subtitle::JobId id, QString srtPath);
    void failed(subtitle::JobId id, int code, QString message);
};
```

---

## 第 5 节：对现有代码与头文件的去留建议

### 5.0 两条既有冻结规则（本节所有“需批准”的依据）

1. **M0 头文件冻结**：`subtitle/` 下全部 `.h` 的公共签名、字段语义、错误码数值只追加不修改，**追加也要双方同意**并同步 `docs/subtitle/interface-contract.md`（`docs/subtitle/work-packages.md:67`、`:110-112`）；`private:` 段不受约束（`:68`）；`tools/asr_host/src/` 下除 `engine_fake.h`（参数名）与 `fake_host_script.h`（脚本格式）外为 C 包内部接口（`:69`）。
2. **伪流式路径行为冻结**（T02）：`host_runtime.cpp`、`segment_state_machine.cpp`、`local_agreement.cpp`、`subtitle_merger.cpp`、`degrade_controller.cpp`、`recording_health.cpp`、`host_watchdog.cpp`、`subtitle_job_runner.cpp`、`subtitle_service.cpp`、`asr_host_client.cpp` 等的行为冻结，187 项回归清单必须全绿；**删除老路径需用户书面批准，并满足 O14 c.1 P1–P6 与 v3 G3（D10）**（`docs/subtitle/pseudo-stream-freeze.md` §1.1 表、§1.2 第 1–6 条、§1.3）。

**由此得出的实施原则**：Phase 1–4 **只新增、不删除**——新 OBS 对齐链路与冻结的伪流式链路并存（`SubtitleService` 按设置 `asr/pipeline=obs|legacy` 选择，默认 `obs`），187 项清单持续可跑；所有“删除”项集中到 **Phase 5**，以一次书面解冻批准完成。

### 5.1 `tools/asr_host/` 的去留

**建议：“拆用 + 封存”，不删除。**

| 部分 | 处置 | 说明 |
|---|---|---|
| `src/asr_engine.h/.cpp`、`stream_engine.cpp`、`engine_sherpa*.{h,cpp}`、`engine_fake*.{h,cpp}`、`fake_hooks.h` | **复用**（编入新 DLL） | 新目标 `subrec_asr_engine`（SHARED）直接编译这些源，引擎代码只有一份 |
| 新增 `capi/subrec_asr_capi.h/.cpp` | **新增** | C ABI 层 + 异常收口 + `CapiEngine`（VAD 封口→离线定稿；可选流式草稿） |
| `src/host_runtime.*`、`segment_state_machine.cpp`、`spool_tail_reader.cpp`、`protocol_io.cpp`、`stream_channel.*`、`host_options.*`、`main.cpp`、`fake_host/*` | **暂封存**（保留为可选子进程后端的历史实现） | 继续由 CI 编译与 `asr_host_tests` 回归（伪流式清单需要），不进入第一版运行链路；未来 `ChildProcessBackend` 的极简壳复用 `parent_watch.cpp` 与 Job Object 逻辑，不复用行协议 |
| `CMakeLists.txt` | **改造** | `:38-59` 保持 `subrec_asr_core`；新增 `subrec_asr_engine`（MSVC+sherpa）与 `subrec_asr_engine_fake`（任意工具链），复用 `:66-92` sherpa 查找逻辑与 `:25-30` /MT 设置 |

### 5.2 对照 M0 冻结清单逐项去留

| 冻结项 | 文件 | 去留 / 改动性质 | 阶段 | 需用户解冻批准 |
|---|---|---|---|---|
| `subtitle/*.h` | `subtitle_types.h` | 只追加（`AsrResult` 若放共享头则在此追加；推荐放 `runtime/asr_backend.h`，则本文件**不改**） | — | 推荐方案下否 |
| | `subtitle_error.h` | 不改（301/302/305 已覆盖动态加载） | — | 否 |
| | `subtitle_clock.h` | 不改 | — | 否 |
| `subtitle/**/*.h`（tap） | `tap/audio_tap.h` | **只追加** `backlogSamples()`、`dropOldest()`、2 个 `Stats` 字段 | P1 | **是**（追加也需双方同意） |
| | `tap/recording_hook.h` | 不改 | — | 否 |
| （audio） | `audio/mono_resampler_16k.h` | 不改 | — | 否 |
| | `audio/pcm_spool.h` | 暂封存，不改 | — | 否 |
| | `audio/ingest_worker.h` | 删除 | P5 | **是**（删除冻结头 + 伪流式解冻） |
| （core） | `core/cue_builder.h`、`subtitle_writers.h`、`text_normalizer.h`、`hallucination_filter.h`、`glossary.h`、`event_tags.h`、`itn_extra.h`、`diagnostic_log.h` | 不改 | — | 否 |
| （live） | `live/subtitle_merger.h`、`sentence_fixer.h` | 不改（新会话只调用已有 `onFinal/onStream/onSplice/flushPart/finalize`） | — | 否 |
| | `live/local_agreement.h` | 暂封存，不改 | — | 否 |
| | `live/host_watchdog.h` | 暂封存，不改 | — | 否 |
| | `live/degrade_controller.h` | 删除 | P5 | **是** |
| | `live/recording_health.h` | 删除 | P5 | **是** |
| （host） | `host/asr_host_client.h`、`asr_host_client_factory.h`、`asr_protocol.h`、`job_limits.h` | 暂封存，不改 | — | 否 |
| | `host/subtitle_metatypes.h` | 只追加 `AsrResult` 元类型 | P3 | **是** |
| （service） | `service/subtitle_service.h` | P3 只追加 `setBackendFactory(AsrBackendFactory*)`；P5 删除 `onRecorderHealth(…, RecordingEvidence)` 重载与 `restoreLive`（或保留空实现，见 D4） | P3/P5 | **是** |
| | `service/subtitle_job_runner.h` | 删除 | P5 | **是** |
| | `service/refine_scheduler.h` | 暂封存，不改 | — | 否 |
| | `service/subtitle_diagnostics.h` | 只追加 lag/drop/rtf 字段 | P3 | **是** |
| | `models/model_manager.h` | 不改 | — | 否 |
| 新增头 | `subtitle/runtime/*.h`（6 个）、`subtitle/service/subtitle_session.h` | 新增（受 m0_check 自洽检查，`subtitle/m0_check/CMakeLists.txt:5-7`） | P1–P3 | **是**（新增冻结区头文件） |
| `tools/asr_host/src/*.h` | `asr_engine.h`、`engine_sherpa*.h`、`engine_fake_stream.h`、`stream_channel.h`、`host_options.h`、`host_runtime.h`、`fake_hooks.h` | 不改（C 包内部接口） | — | 否（属 C 包，通知 ZCode 归属方） |
| `*engine_fake.h` | `tools/asr_host/src/engine_fake.h` | 不改（假 DLL 沿用其 `--fake` 参数名） | — | 否 |
| `*audio_tap.h` | 同上 `subtitle/tap/audio_tap.h` | 只追加 | P1 | **是** |
| fake_host 脚本格式 | `tools/asr_host/fake_host/fake_host_script.h` | 暂封存，不改 | — | 否 |
| `.github` | `.github/workflows/windows-build.yml` | 改造：`:297-316` 增 `subrec_asr_engine_fake` 与 `subtitle_runtime_tests`；`:728-747` 增 DLL 构建/测试/组装；`:868` 增必需文件 | P2/P4 | **是**（CI 改动与 push/手动触发按 D2，`docs/subtitle/t23-release-checklist.md`） |
| | `.github/workflows/ui-tests.yml` | 不改 | — | 否 |
| `packaging` | `packaging/asr/manifest.json` | `runtime.ship` 追加 `subrec_asr_engine.dll`（自建产物，无 size pin，另记 SHA256 于构建日志） | P4 | **是** |
| | `packaging/asr/assemble.py`、`test_asr.py`、`README.md` | 追加 `--engine-dll` | P4 | **是** |
| | `packaging/installer/package.py`、`test_package.py` | `validate_asr` 白名单（`:51,:61`）追加 DLL；`subrec-asr.exe` 是否仍必需见 D3 | P4 | **是** |
| | `packaging/installer/SubRec.iss` | 不改（`:78-80` 已通配 `asr\*.dll`） | — | 否 |
| 录制链路（非 M0，但影响冻结行为） | `thread/ffvencoderthread.*`、`recorder/ffrecorder.h`、`recorder/ffrecoder.cpp`、`main.cpp:1142-1148` | 删除 rec 证据链 | P5 | **是**（改变冻结的 rec 降级行为） |
| 文档 | `docs/subtitle/interface-contract.md`、`work-packages.md`、`pseudo-stream-freeze.md` | 同步追加记录 / 解冻记录 | 各阶段 | 随对应批准 |

### 5.3 增删规模量化（估算）

**产品代码**

| 类别 | 文件数 | 估算行数 | 明细 |
|---|---|---|---|
| 新增 | 16 | **≈ 2,400** | `runtime/asr_backend.h(110)/.cpp(60)`、`asr_engine_library.h(60)/.cpp(160)`、`inprocess_dll_backend.h(50)/.cpp(260)`、`live_asr_worker.h(120)/.cpp(380)`、`audio_archive_sink.h(50)`、`offline_finalizer.h(55)`、`timeline_mapper.h(55)`、`runtime/CMakeLists.txt(25)`、`service/subtitle_session.h(70)/.cpp(380)`、`capi/subrec_asr_capi.h(150)/.cpp(420)` |
| 改造 | ~16 | **≈ 600 行变动** | `audio_tap.h/.cpp(+65)`、`subtitle_service.h/.cpp(~250)`、`subtitle_metatypes.h(+3)`、`subtitle_diagnostics.h(+8)`、`subtitle/CMakeLists.txt(+3)`、`m0_check/CMakeLists.txt(+1)`、`tools/asr_host/CMakeLists.txt(+40)`、`capture/autotest_subtitle.h(~30)`、`main.cpp(~10)`、`windows-build.yml(+15)`、`manifest.json/assemble.py/package.py(+20)` |
| 删除（P5，需批准） | 8 文件 + 3 处片段 | **≈ 1,900** | `degrade_controller.h/.cpp(89+233)`、`recording_health.h/.cpp(81+238)`、`ingest_worker.h/.cpp(50+200)`、`subtitle_job_runner.h/.cpp(52+890)`；片段：`ffvencoderthread.*`(~45)、`ffrecorder.h/ffrecoder.cpp`(~30)、`main.cpp`(~8) |
| 暂封存（不动） | subtitle 14 + asr_host 14 | **≈ 5,250** | subtitle：`pcm_spool`(214)、`local_agreement`(211)、`host_watchdog`(177)、`asr_host_client*`(448)、`asr_protocol`(1538)、`job_limits`(40)、`refine_scheduler`(64)；asr_host：`host_runtime`(1247)、`segment_state_machine`(190)、`spool_tail_reader`(209)、`protocol_io`(115)、`stream_channel`(182)、`parent_watch`(73)、`host_options`(67)、`main`(84)、`fake_host`(388) |

**测试代码**

| 类别 | 文件数 | 估算行数 | 明细 |
|---|---|---|---|
| 新增 | 6 | **≈ 1,860** | `tests/subtitle_runtime/CMakeLists.txt(40)`、`fake_asr_backend.h(120)`、`runtime_tests.cpp(600)`、`capi_loader_tests.cpp(300)`；`tests/asr_host/test_capi.cpp(350)`；`tests/subtitle_service/session_tests.cpp(450)` |
| 改造 | 3 | **≈ 280 行变动** | `tests/subtitle_tap/tap_tests.cpp(+80)`、`tests/subtitle_pipeline/pipeline_tests.cpp(+200，真实 FFAEncoderThread + FakeAsrBackend)`、`tests/asr_host/CMakeLists.txt(+注册)` |
| 删除（P5，需批准） | 7 文件 + 2 处片段 | **≈ 3,250** | `tests/subtitle_live/w_degrade.cpp(235)`、`w_rec_health.cpp(189)`、`w_rec_replay.cpp(684)`、`w_stream_hysteresis.cpp(488)`、`w_stream_lag.cpp(231)`、`legacy/degrade_controller_89902bd.*(221)`；片段：`tests/subtitle_service/service_tests.cpp` 中依赖 Runner/降级的用例(~1,100/1,675)、`tests/subtitle_audio/audio_tests.cpp` 中 `IngestWorker` 用例(~100) |
| 暂封存（继续运行） | — | ≈ 8,300 | `tests/asr_host/*`(7,823，含 legacy 2,236)、`w_watchdog.cpp`(269)、`tests/subtitle_host/host_tests.cpp`(232) |

**净效果**：P5 完成后运行链路代码由“tap→ingest→spool→runner→QProcess→protocol→host runtime→engine”8 跳缩短为“tap→LiveAsrWorker→DLL→engine”3 跳；产品代码净变化约 **+2,400 − 1,900 ≈ +500 行**，但**运行链路复杂度**（状态机、跨进程协议、看门狗）减少约 **7,000 行**（删除 + 封存不再参与运行）。

---

## 第 6 节：分阶段实施计划、AI 开发工时与 PC3「验证 OBS 短板」对照测试

### 6.1 分阶段实施计划（每阶段可独立编译与单测验证）

验证环境约定：P1/P2/P3 的纯 C++ 与 Qt 单测可在 Linux 本地（`cmake -S subtitle`、`cmake -S tools/asr_host`，见 `docs/subtitle/work-packages.md` §5）与 CI build job（MinGW）验证；P4 真引擎在 CI `asr-msvc` job 与 PC3 验证。工时为 **AI 实际编码 + 本地编译/单测迭代** 时间，不含 CI 排队与用户评审等待。

| Phase | 目标 | 改动文件 | 验收单测 / 检查（全部新增，ctest 标签 `ci`） | AI 工时 |
|---|---|---|---|---|
| **P0 批准与契约** | 用户批准第 7 节决策；把第 4 节接口追加写入 `docs/subtitle/interface-contract.md`（新增 A10–A13 条目）与 `work-packages.md` §7 | 文档 2 个 | 无代码；`subtitle_header_check_pure` 不受影响 | **1.5 h** |
| **P1 音频旁路 + 运行时骨架** | `AudioTap` 追加消费者 API；`asr_backend.h`、`timeline_mapper.h`、`audio_archive_sink.h`、`offline_finalizer.h`、`LiveAsrWorker`；`FakeAsrBackend` | `subtitle/tap/audio_tap.h/.cpp`；新 `subtitle/runtime/*`（含 CMakeLists）；`subtitle/CMakeLists.txt`（`add_subdirectory(runtime)`、`subtitle_pure` 追加）；新 `tests/subtitle_runtime/*`；`tests/subtitle_tap/tap_tests.cpp` | `tap_backlog_counts_unreleased`、`tap_drop_oldest_keeps_latest_and_flags_splice`、`tap_producer_waitfree_unchanged`（沿用 `maxPushNs`）、`timeline_pause_boundaries_monotonic`、`worker_feeds_contiguous_16k`、`worker_gap_fill_zero`、`worker_lag_drop_oldest_marks_boundary`、`worker_archive_receives_full_audio_before_drop`、`worker_splice_forwards_boundary`、`worker_eof_flushes_backend`、`worker_abort_skips_flush`、`worker_backend_failure_reports_once_and_keeps_draining`、`worker_tap_emergency_drop` | **10 h** |
| **P2 C ABI DLL + 动态加载** | `subrec_asr_capi.h/.cpp`；`subrec_asr_engine_fake`（任意工具链）；`AsrEngineLibrary`、`InProcessDllBackend` | 新 `tools/asr_host/capi/*`；`tools/asr_host/CMakeLists.txt`；新 `subtitle/runtime/asr_engine_library.*`、`inprocess_dll_backend.*`；新 `tests/subtitle_runtime/capi_loader_tests.cpp`、`tests/asr_host/test_capi.cpp` | `capi_version_mismatch_is_302`、`capi_missing_dll_is_301`、`capi_missing_symbol_is_302`、`capi_buffer_too_small_keeps_result_queued`、`capi_exception_becomes_status`（假引擎注入抛异常）、`capi_bad_alloc_is_105`、`capi_cancel_from_other_thread`、`inproc_backend_roundtrip_fake_dll`（主程序工具链加载假 DLL：Linux dlopen / CI MinGW LoadLibrary）、`capi_utf8_model_path`（沿用 `test_utf8_paths.cpp` 用例思路） | **12 h** |
| **P3 会话 + 服务接入（新旧并存）** | `SubtitleSession`；`SubtitleService` 按 `asr/pipeline` 选择 obs/legacy；诊断字段；AutoTest | 新 `subtitle/service/subtitle_session.*`；`subtitle_service.h/.cpp`（只追加 `setBackendFactory`）；`subtitle_metatypes.h`、`subtitle_diagnostics.h`；`subtitle/m0_check/CMakeLists.txt`（Qt 列表）；`main.cpp`（注入 factory）；`capture/autotest_subtitle.h`；新 `tests/subtitle_service/session_tests.cpp`；`tests/subtitle_pipeline/pipeline_tests.cpp` | `session_final_to_srt_part_throttled`、`session_finalize_writes_srt_atomically`、`session_boundary_blocks_cue_crossing`、`session_backend_open_failure_sets_unavailable`、`session_dropped_ranges_logged`、`service_pipeline_switch_obs_legacy`；pipeline：`obs_cue_start_error_le_30ms`、`obs_no_cue_crosses_splice`、`obs_final_within_1s_after_pause`、`obs_encoder_throughput_unaffected_by_slow_backend`（< 5 %，对齐 `work-packages.md` G 行既有标准）；**伪流式 187 项清单全绿**（legacy 路径未改） | **12 h** |
| **P4 真引擎 + CI/打包** | MSVC 构建 `subrec_asr_engine.dll`（sherpa）；asr 产物组装；autotest 包合入；PC3 模型用例 | `tools/asr_host/capi/subrec_asr_capi.cpp`（sherpa 分支）；`.github/workflows/windows-build.yml`（`:297-316`、`:728-747`、`:868`）；`packaging/asr/manifest.json`、`assemble.py`、`test_asr.py`、`README.md`；`packaging/installer/package.py`、`test_package.py` | `asr-msvc` job：`test_capi` 全绿 + `needs_asr_model` 新用例 `capi_sensevoice_growing_wav_keywords_rtf`（PC3 手动，对齐现有 `sherpa_growing_wav_keywords_rtf`）；`python3 packaging/asr/test_asr.py`、`python3 packaging/installer/test_package.py`；AutoTest `record_seconds_subtitle_live` 在 obs 路径出 `.srt` | **7 h** |
| **P5 解冻删除（需书面批准）** | 删除 L0–L4、rec 证据链、IngestWorker、Runner；legacy 开关移除或改为“子进程后端”入口 | 见 5.2/5.3 删除项；测试删除项；`docs/subtitle/pseudo-stream-freeze.md` 解冻记录 | 全量 ctest 零新增失败；`subtitle_header_check_*` 通过；`subtitle_m0_link_check` 通过（`m0_check/link_check.cpp` 同步去掉已删桩调用） | **6 h** |
| **P6 PC3 对照测试工具** | 日志解析与判定脚本（扩展 `tools/subtitle_eval/`）、测试矩阵驱动脚本 | 新 `tools/subtitle_eval/obs_gap_eval.py`、`tools/run_obs_shortfall_matrix.ps1`；新增 `[SubDiag:obs]` 诊断行（lag/drop/rtf/backlog，1 Hz） | 脚本自测（离线样例日志） | **6 h** |
| **合计** | | | | **54.5 h** |
| **含 30 % 余量** | （CI 往返、Windows 特有问题、PC3 反馈修正） | | | **≈ 71 h** |

关键路径：P1 → P2 → P3 → P4（约 41 h）；P6 可与 P4 并行；P5 依赖用户批准，可在 PC3 测试（6.2）之后再做——**推荐 PC3 测完再决定 P5**，因为若测试结论是“必须子进程”，legacy 子进程代码可作为 `ChildProcessBackend` 的参考来源。

### 6.2 PC3「验证 OBS 模式短板」对照测试设计

**对照组设计**：同一 PC3、同一构建（autotest 包，含 `asr/`），对比三组：
- **G0 无字幕**（`asr/mode=off`）：录制基线；
- **G1 OBS 对齐版**（`asr/pipeline=obs`，同进程 DLL）；
- **G2 现行冻结版**（`asr/pipeline=legacy`，子进程 + L0–L4），仅在 P5 之前可测，作为“隔离模型”的参照。

**统一输入**：用 `tools/dynamic_fullscreen_overlay.ps1`（现有动态画面）+ 固定的 60 min 参考音频（带逐句参考文本，中英混说比例 ≥ 15 %）经扬声器/虚拟声卡回采，确保三组输入一致。

#### 测试矩阵

| ID | 场景 | 时长 / 次数 | 负载与操作 | 主要目的 |
|---|---|---|---|---|
| T1 | 基线长录 | 30 min ×3、60 min ×3 | 仅录制 + 字幕 | RTF、lag、内存增长、字幕质量基线 |
| T2 | 高 CPU 竞争 | 30 min ×3 | 后台 `x264 --preset veryslow` 转码或 CPU 压测占满 (逻辑核 − 1) | 丢旧帧频率、录制是否被拖累 |
| T3 | 高 GPU 竞争 | 30 min ×3 | 3D 基准/游戏全屏 + NVENC/AMF 编码 | GPU 竞争下录制与识别相互影响 |
| T4 | 同进程异常演练 | 每类 ×5 | 假 DLL 注入：访问违例、C++ 异常、`std::bad_alloc`、长时间挂起（解码 > 60 s）、`abort()` | 同进程故障对录制成片的破坏程度（mp4 能否正常收尾） |
| T5 | 真实 OOM 风险 | 60 min ×2 | 低内存机器配置或后台占用使可用内存 < 2 GB；开启流式草稿模型 + SenseVoice | 双模型内存峰值、提交内存增长 |
| T6 | 丢旧帧缺漏率 | T1/T2/T3 产物复用 | 以停录后全量离线重识别（同模型、无丢弃）为参照 | 量化 drop-oldest 导致的成片字幕缺漏 |
| T7 | 暂停 / 恢复 | 20 min ×3，每次 10 次暂停（1–30 s 随机） | 手动/脚本暂停 | mp4 与字幕时间轴一致性 |
| T8 | DLL 环境异常 | 各 ×1 | 删除 `asr\onnxruntime.dll`、放置不同版本 `onnxruntime.dll` 于 System32/PATH、替换旧版 `subrec_asr_engine.dll` | 加载失败是否优雅降级为 unavailable、录制不受影响 |

#### 关键观测指标与判定门槛

| 指标 | 数据来源 | 判定门槛（OBS 模式“合格”） |
|---|---|---|
| M1 录制视频丢帧增量 | `[VideoClock] slot_event`（`thread/ffvencoderthread.cpp:219-229`，录制自身诊断，保留）统计 lagged+early；G1 − G0 | ≤ **0.2 % 帧**（沿用 `DegradeThresholds::recDropFrameRatio = 0.002` 的量级，`degrade_controller.h:46`，**仅作离线判定，不回灌运行时**） |
| M2 音频旁路开销 | `AudioTap::Stats.maxPushNs`、`droppedBlocks` | `maxPushNs` p99 ≤ 50 µs；`droppedBlocks == 0`（生产者侧环满丢最新不得发生） |
| M3 识别积压 | `[SubDiag:obs] lagSec`（1 Hz） | T1：p95 ≤ 3 s；T2/T3：p95 ≤ 6 s，且 `lagSec` 不超过 `maxLagMs` |
| M4 丢旧比例 | `lagDroppedSamples16k / received16k` | T1：**0**；T2/T3：≤ **1 %** |
| M5 成片字幕缺漏率 | `obs_gap_eval.py`：参考句在成片 `.srt` 中未出现（编辑距离匹配）的比例；同时与离线全量重识别对比 | T1：≤ 1 %；T2/T3：≤ **2 %**；与离线全量 CER 差 ≤ **3 个百分点** |
| M6 RTF | `decodeMs / 音频时长` EWMA | T1：≤ 0.5 |
| M7 进程内存 | 每 10 s 采样 Private Bytes / Commit | 60 min 增长 ≤ 200 MB；ASR 增量峰值 ≤ **1.5 GB**（沿用 `JobLimits::processMemoryBytes`，`job_limits.h:13`） |
| M8 同进程致命故障 | T4/T5/T1–T3 中因 ASR 导致的进程终止或 mp4 未正常收尾 | 自然运行（T1–T3、T5）**0 次**；T4 中 C++ 异常/bad_alloc 类 **100 % 被拦截**为 `onFailed`、录制继续 |
| M9 时间轴一致性 | T7：cue 起点 vs 参考音频句起点；cue 与暂停边界关系 | cue 起点误差 ≤ **30 ms**（沿用 `work-packages.md` G 行标准）；**0** 条 cue 跨越暂停边界；暂停后 ≤ 1 s 出 final；60 min 漂移 ≤ 50 ms |
| M10 加载异常处理 | T8 | 全部表现为 `available=false`/`EngineRuntimeMissing(301)`/`EngineSymbolMissing(302)`，录制 0 影响 |

### 6.3 实测指标 → 激活哪个预留接口（决策表）

| 触发条件（任一满足即触发） | 激活的预留接口 | 具体动作 |
|---|---|---|
| M8：自然运行出现 ≥ 1 次因 ASR 导致的进程终止/mp4 损坏；或 T4 中 SEH 类故障（访问违例/挂起）导致 mp4 无法收尾的比例 > 0（同进程无法恢复）且用户认为该风险不可接受；或 M7 ASR 增量峰值 > 1.5 GB / 60 min 增长 > 200 MB；或 M10 出现无法通过加载路径规避的 DLL 冲突；或 M1 > 0.2 % 且 G2（子进程 + CPU 硬帽）明显更低 | **`IAsrBackend` → `ChildProcessBackend`** | 实现极简子进程壳（加载同一 `subrec_asr_engine.dll`，stdin 推 PCM/stdout 回结果）+ `JobLimits::forLive` + `HostWatchdog` 心跳/退避子集；`asr/executor` 默认改为 `child` |
| M4 > 1 %，或 M5 > 2 %（T2/T3） | **`IAudioArchiveSink` → `WavArchiveSink`** | 由 `PcmSpool` 改造，旁路写 16k WAV（在丢旧之前），为离线终稿提供完整音频 |
| M5 与离线全量 CER 差 > 3 个百分点，或 M4 > 1 % 且用户要求成片字幕完整 | **`IOfflineSubtitleFinalizer` → `ArchiveRefineFinalizer`**（依赖上一行） | 停录后对 `DroppedRange` 区间（或全篇）离线补跑，原子替换 `.srt`，实时稿另存 `.live.srt` |
| M9：cue 起点误差 > 30 ms、或任意 cue 跨暂停边界、或 60 min 漂移 > 50 ms | **`ITimelineMapper` 扩展实现** | 在 `PauseTimelineMapper` 中加入偏移/漂移校正（或引入编码器 pts 校准点），调用方不变 |
| M3 p95 > 6 s 但 M4 ≤ 1 %、M5 ≤ 2 % | 不激活接口，仅校准 | 调整 `LagPolicy`（`maxLagMs`/`keepMs`）与 `num_threads`，必要时关闭流式草稿 |

---

## 第 7 节：需要用户拍板的关键决策点

### D1 识别执行形态（第一版）

- **背景**：主程序 MinGW/libstdc++（`windows-build.yml:176-191`），sherpa/ORT 为 MSVC `/MT`（`manifest.json:6,21-31`），C++ ABI 不通；用户要求“尽量与 obs 一致”。
- **选项**
  - **A. 自有 MSVC 封装 DLL `subrec_asr_engine.dll` + 主程序动态加载**（第 1.2 节方案 2）。
  - B. 主程序直接 `LoadLibrary("sherpa-onnx-c-api.dll")`，VAD/切段/结果拷贝在主程序侧重写。
  - C. 保留极简子进程壳（方案 3）。
- **利弊**：A 最贴近 OBS 插件模型、异常在 DLL 内收口、引擎代码复用、未来子进程壳可加载同一 DLL；需新增 ~570 行 C ABI 层与 CI 构建一步。B 少一个自建 DLL，但 sherpa 结构体布局直接进入主程序 ABI、C++ 异常无收口、需在主程序重写 ~600 行引擎胶水。C 隔离最好、CI 现成，但与 OBS 模型不一致、主程序仍需进程管理与协议。
- **推荐：A。**

### D2 新旧链路并存与删除时机（涉及两项冻结的解冻）

- **背景**：M0 头文件冻结（`work-packages.md:67`）与伪流式行为冻结（`pseudo-stream-freeze.md` §1.3，删除老路径需书面批准 + P1–P6 + G3）。
- **选项**
  - **A. P1–P4 新旧并存（`asr/pipeline=obs|legacy`，默认 obs），PC3 对照测试后再一次性批准 P5 删除。**
  - B. 现在一次性批准解冻，P1 起直接删除 L0–L4/rec 证据链/Runner/IngestWorker。
  - C. 永久保留 legacy 子进程链路作为“隔离后端”，不删除。
- **利弊**：A 风险最低、187 项回归清单持续有效、PC3 可做 G1/G2 对照，代价是 P5 前代码量暂增约 2.4k 行；B 最快变精简，但失去对照组且一次性作废回归清单；C 无删除风险，但长期维护两套链路，背离“精简”目标。
- **推荐：A**（本次请批准 P1–P4 所需的“只追加”头文件改动：`audio_tap.h`、`subtitle_metatypes.h`、`subtitle_service.h`、`subtitle_diagnostics.h` 追加，以及 `subtitle/runtime/*.h`、`subtitle_session.h` 新增；P5 删除另行批准）。

### D3 `asr/` 打包内容与正式包策略

- **背景**：正式包不含 `asr/`（`windows-build.yml:13-14,642-651`），`package.py:51,61` 对 `asr/` 白名单校验且要求 `subrec-asr.exe`。
- **选项**
  - **A. 第一版 `asr/` 同时包含 `subrec_asr_engine.dll` 与 `subrec-asr.exe`（legacy 仍可选），正式包仍不带 `asr/`；P5 后移除 exe。**
  - B. 第一版 `asr/` 只带 DLL（需与 P5 同步，legacy 不可用）。
  - C. 正式包开始附带 `asr/`（不含模型）。
- **利弊**：A 与 D2-A 配套、白名单只追加一项、正式发布不受影响；B 包更小但与并存策略冲突；C 改变既有发布决定、增加许可材料与安装包体积（约 22 MB DLL），应在 PC3 结论后再议。
- **推荐：A。**

### D4 UI 与冻结属性的兼容方式

- **背景**：`SubtitleService` 的 `degradeLevel/degradeReason/restoreLive/refineState/lagSeconds` 被 `ui/backend/subtitle_view.*`、`ui/qml/components/SubtitleBadge.qml`、`ui/qml/pages/record/ControlBar.qml`、`capture/autotest_subtitle.h` 使用（共 30 处引用）。
- **选项**
  - **A. 属性名全部保留：`degradeLevel` 只取 0（正常）/4（失败）；发生丢旧时 `state` 短暂为 `"lagging"`、`degradeReason`=“识别跟不上，已跳过部分音频”；`restoreLive` 空操作；`refineState` 恒空。**
  - B. 删除 L 级属性并同步改 QML 与 AutoTest。
  - C. 保留旧属性并新增 `droppedSeconds` 属性显示累计跳过时长。
- **利弊**：A 零 UI 改动、零 QML 回归风险；B 最干净但扩大改动面到 UI 批次；C 信息更完整但需要 UI 设计与文案评审。
- **推荐：A**（C 作为 PC3 后的可选增强）。

### D5 第一版实时显示方式与过载参数

- **背景**：G1 决议已选流式草稿模型 `streaming-paraformer-bilingual-zh-en-int8`，按需下载、默认关闭（`work-packages.md` §7 第 5 条）；OBS 模式只按自身积压丢旧。
- **选项**
  - A. 只做 SenseVoice + VAD 段定稿（无草稿，显示延迟≈一句话时长）。
  - **B. DLL 同时支持流式草稿（沿用 G1 模型与 `asr/streamModelId` 设置，默认关闭）；关闭时行为等同 A。丢旧参数初值 `maxLagMs=8000`、`keepMs=2000`，PC3 校准。**
  - C. 恢复伪流式 partial（SenseVoice 定时重解码 + LocalAgreement）。
- **利弊**：A 最简单但实时感弱；B 复用已完成的 `SherpaStreamEngine`（`engine_sherpa_stream.cpp` 200 行）与 G1 许可结论，默认关闭不增加负载；C 重解码开销大（R1 预算 25 %），与“精简”冲突。
- **推荐：B。**

