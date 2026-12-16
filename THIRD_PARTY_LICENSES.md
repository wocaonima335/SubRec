<!-- DRAFT / 草稿，需律师审核。This is an engineering inventory, not legal advice. -->

# 第三方许可证清单 / Third-Party Licenses (DRAFT)

字录（SubRec）本身以 **GPL-3.0** 发布（见 [LICENSE](LICENSE)）；项目方计划另行提供**商业（闭源）授权版本**（双重授权）。本文列出本项目链接、随包分发或在仓库中带有的第三方材料及其许可证，并说明与 GPL-3.0 及商业授权的兼容性。

SubRec (字录) is released under **GPL-3.0** ([LICENSE](LICENSE)); the maintainers plan to offer a separate commercial (closed-source) edition (dual licensing). This file lists third-party material the project links against, ships with, or carries in the repository, and how it interacts with GPL-3.0 and a commercial edition.

- **本仓库不含** FFmpeg 二进制/头文件、Qt、OpenCV 或任何预编译 DLL。FFmpeg 和 Qt 由构建者自行提供（见 README “构建”）。不使用 git submodule，也没有包管理清单（`vcpkg.json`、`conan` 等）。
  This repository does **not** contain FFmpeg binaries/headers, Qt, OpenCV or any prebuilt DLL. Builders provide FFmpeg and Qt themselves. There are no git submodules and no package manifests.
- 证据等级 / Evidence levels：**[文件]** = 在文件或 DLL 内嵌字符串中直接看到；**[知识]** = 来自对上游许可证的了解，未在本仓库内验证，**发布前必须逐项核对上游**。

> 结论先行 / TL;DR
> 1. 发布包随附的 FFmpeg 是 SubRec 用自己的脚本从**固定的上游源码**（FFmpeg 另加 SubRec 补丁 `0001-ddagrab-export-present-time.patch`，见 §1）构建的最小构建（FFmpeg **n8.0.3**、x264、libvpl、nv-codec-headers、AMF 头文件）：`--enable-gpl --enable-libx264`，**无** `--enable-version3`、**无** `--enable-nonfree`，整体为 **GPL-2.0-or-later**。与 **GPL-3.0 的开源版本兼容**，但**使该二进制不能进入闭源商业版本**。
> 2. 商业版本需要：换成**不含 x264 的 LGPL 构建**（`packaging/ffmpeg` 的 `lgpl` 变体，尚未运行；还要先在 `encoder/ffvencoder.cpp` 里加入 `h264_mf` 作软件编码回退并测试），或为 x264 取得商业授权；同时需处理 H.264/AAC 的专利池问题（非版权问题）。
> 3. Qt 6 各模块均可在 GPLv3 项目中使用；对商业版本需**动态链接 + 遵守 LGPLv3**，或购买 Qt 商业授权。
> 4. CLA **不能**覆盖任何第三方材料，包括 `reference/ffmpeg-fftools/ffmpeg_mux.c`（见 §3）。
> 5. 本项目代码由维护者本人及 AI 工具编写；`icons/*.png` 由维护者本人制作，按 GPL-3.0 发布。新界面的 `ui/icons/*.svg` 来自 iconfont.cn「Ant Design 官方图标库」，**许可仍未解决**；维护者已决定接受该风险，允许在预发布中分发含新界面的构建（CI 发布包现为新界面构建），这**不等于**已取得许可（见 §3、§5 第 7 条）。除这些图标外，仓库中唯一的整文件第三方拷贝是 `reference/ffmpeg-fftools/ffmpeg_mux.c`（FFmpeg，**LGPL-2.1-or-later**，保留原版权头，不参与编译）。拷贝检测是启发式的，结论有局限，见 §6。

---

## 1. FFmpeg（外部依赖，核心）

**如何提供 / How it is provided：** 二进制不随仓库提供。构建时用 `-DFFMPEG_ROOT=<path>` 或环境变量 `SUBREC_FFMPEG_ROOT` 指定含 `include/`、`lib/`、`bin/` 的 FFmpeg **共享（shared）**构建；未提供时 CMake 报错（`cmake/SubRecFFmpeg.cmake`）。CMake 会把 `${FFMPEG_ROOT}/bin/*.dll` 复制到输出目录与安装目录（`CMakeLists.txt`）。官方包使用的 FFmpeg 由 [`packaging/ffmpeg/build-ffmpeg.sh`](packaging/ffmpeg/build-ffmpeg.sh) 从固定提交（[`versions.env`](packaging/ffmpeg/versions.env)）在 Linux 上交叉编译（MinGW-w64）得到，CI 中见 `.github/workflows/windows-build.yml` 的 `ffmpeg` 任务。
The FFmpeg of the official packages is built by `packaging/ffmpeg/build-ffmpeg.sh` from pinned commits (`versions.env`), cross-compiled with MinGW-w64; in CI it is the `ffmpeg` job of `windows-build.yml`. You can also supply any other shared FFmpeg build via `FFMPEG_ROOT` (then its own license applies).

**随包版本 / Version shipped [文件：`packaging/ffmpeg/versions.env`，首次真实构建已通过自检]：** FFmpeg **n8.0.3**，commit `8ae0b34901ba60a802f183ee75a250a9fc3e09a5`，**另加一个 SubRec 补丁** [`packaging/ffmpeg/patches/0001-ddagrab-export-present-time.patch`](packaging/ffmpeg/patches/0001-ddagrab-export-present-time.patch)（ddagrab 把桌面呈现时间导出为帧元数据；LGPL-2.1-or-later，与所改文件相同）。`build-ffmpeg.sh` 在固定提交的导出副本上应用该补丁后再编译；`sources/` 中的 `ffmpeg-n8.0.3.tar.xz` 是未修改的上游源码，补丁另以 `sources/ffmpeg-0001-ddagrab-export-present-time.patch` 随附（构建脚本包内也有一份），SHA-256 记录在 `BUILD_CONFIG.txt`，见 [`packaging/ffmpeg/README.md`](packaging/ffmpeg/README.md) §2a。DLL（合计约 11 MB）：`avutil-60 avcodec-62 avformat-62 avfilter-11 avdevice-62 swscale-9 swresample-6`。其它 FFmpeg 版本需自行验证 API 兼容性。

**对应源码 / Corresponding source：**

| 组件 / Component | 版本 / Version（固定 commit） | 许可证 [知识，发布前核对上游] | 在二进制中的方式 | 源码 / Source |
| --- | --- | --- | --- | --- |
| FFmpeg | n8.0.3，`8ae0b349…`（<https://git.ffmpeg.org/ffmpeg.git>）+ SubRec 补丁 `0001-ddagrab-export-present-time.patch` | LGPL-2.1+；本构建因 `--enable-gpl` 为 **GPL-2.0-or-later** | 共享 DLL | `sources/ffmpeg-n8.0.3.tar.xz`（10.9 MB）+ `sources/ffmpeg-0001-ddagrab-export-present-time.patch` |
| x264 | `stable` 分支 commit `b35605ace3ddf7c1a5d67a2eb553f034aef41d55`（`X264_BUILD 165`；<https://code.videolan.org/videolan/x264>） | **GPL-2.0-or-later**（另有 x264 LLC 商业授权） | 静态链接进 `avcodec-62.dll`，仅 8-bit 4:2:0 | `sources/x264-b35605ace3dd.tar.xz`（0.75 MB） |
| libvpl（Intel oneVPL 调度库） | v2.16.0，`778a66d6…` | MIT | 静态调度库；运行时由 Intel 显卡驱动提供 | `sources/libvpl-v2.16.0.tar.xz`（6.1 MB，整个仓库） |
| nv-codec-headers | n12.2.72.0，`c6927834…` | MIT | 仅头文件；NVENC 运行时由 NVIDIA 驱动提供 | `sources/nv-codec-headers-n12.2.72.0.tar.xz`（66 KB） |
| AMD AMF 头文件 | v1.5.3，`57ee0cfb…` | MIT | 仅头文件；AMF 运行时由 AMD 驱动提供 | `sources/amf-headers-v1.5.3.tar.xz`（62 KB，仅头文件与许可证） |
| MinGW-w64 运行库 | 取自构建工具链（版本记录在 `BUILD_CONFIG.txt`） | libgcc/libstdc++：GPL-3.0 + GCC Runtime Library Exception；winpthreads、mingw-w64 CRT：宽松许可 | 静态链接 | 工具链，未随包提供 |

不再包含 x265，也不再使用此前的预编译 FFmpeg 开发快照（约 70 个外部库）。 / x265 and the previous prebuilt FFmpeg snapshot are no longer part of the packages.

- **发布包内随附 / Shipped inside every release package：** `sources/` 目录由 [`packaging/ffmpeg/collect-sources.sh`](packaging/ffmpeg/collect-sources.sh) 从实际编译的检出生成（`git archive` + `xz -9`），共约 **18 MB**（实测）：

  | 包内路径 / Path | 内容 / Content |
  | --- | --- |
  | `sources/ffmpeg-n8.0.3.tar.xz` | FFmpeg commit `8ae0b349` 的源码（10,873,616 B） |
  | `sources/x264-b35605ace3dd.tar.xz` | x264 commit `b35605ace3dd…` 的源码（747,636 B） |
  | `sources/libvpl-v2.16.0.tar.xz`、`sources/nv-codec-headers-n12.2.72.0.tar.xz`、`sources/amf-headers-v1.5.3.tar.xz` | 其余组件源码（6,090,924 B / 65,888 B / 61,608 B） |
  | `sources/ffmpeg-0001-ddagrab-export-present-time.patch` | 编译前应用到 FFmpeg 源码上的 SubRec 补丁 |
  | `sources/subrec-ffmpeg-build-scripts.tar.xz` | `versions.env`、`build-ffmpeg.sh`、`collect-sources.sh`、构建说明与警告说明（14,492 B） |
  | `sources/BUILD_CONFIG.txt` | 固定的 commit、完整 `./configure` 参数、构建主机与工具链版本、每个 DLL 的 SHA-256 |
  | `sources/SHA256SUMS` | `sources/` 内其它文件的 SHA-256（`sha256sum -c SHA256SUMS` 已在首次构建上通过） |

  CI 会复核 `SHA256SUMS`、必需文件、`BUILD_CONFIG.txt`（无 TODO、为 gpl 变体），并核对包内 DLL 的哈希与 `BUILD_CONFIG.txt` 一致；任一失败时，**打 tag（`v*`）的发布构建会直接失败**；非 tag 构建继续，但包内会有 `sources/INCOMPLETE-DO-NOT-DISTRIBUTE.txt`，**不得对外发布**。DLL 合计约 11 MB（avcodec 4.99 MB、avutil 2.48 MB、swscale 1.81 MB、avformat 0.70 MB，其余更小）。
  `sources/` is generated by `collect-sources.sh` from the exact checkouts that were compiled, about 18 MB (measured). CI re-checks the checksums, required files, `BUILD_CONFIG.txt` and the DLL hashes; tagged builds fail on any problem, other builds are marked `INCOMPLETE-DO-NOT-DISTRIBUTE.txt`.

> **`ffmpeg.exe` 不随包 / not shipped：** 构建也产出 `ffmpeg.exe`（0.46 MB）供验收与 CI 冒烟测试，但 SubRec 直接链接 FFmpeg 库，代码中没有任何启动 `ffmpeg.exe` 的调用，因此不放入发布包（少一个 GPL 可执行文件，也少一份攻击面）。若将来要调用，需放入包并在此登记。
> *(English)* The build also produces `ffmpeg.exe` for acceptance and CI smoke tests only; SubRec never starts it, so it is excluded from the package.

> **已知局限 / Known limits：**
> 1. 首次构建在 Debian 13（GCC 14）上完成；CI 使用 Ubuntu 24.04，工具链版本较旧，已记录在每个 `BUILD_CONFIG.txt` 中。重新构建得到功能相同的库，但不保证逐字节相同的 DLL。
> 2. MinGW-w64 运行库来自构建工具链，工具链本身不随包提供（运行库部分的许可证允许）。
> 3. 构建警告的逐条分类见 [`packaging/ffmpeg/BUILD_WARNINGS.md`](packaging/ffmpeg/BUILD_WARNINGS.md)。
> 4. libvpl 与 OpenH264 的固定值是否为提交 id（而非 tag 对象）尚未单独确认；libvpl 的固定值已在真实构建中通过严格校验（`HEAD` 必须等于该值），OpenH264 仅用于尚未运行的可选变体。
> 5. CI 用 `SUBREC_FFMPEG_TEST_COMPONENTS=0` 构建发布用 FFmpeg 的配置尚未真正运行过；首次 CI 构建可能暴露问题。运行后以 `sources/BUILD_CONFIG.txt`（`test_components=0` 与实际 configure 参数）为准，与本文不符时应更新本文。

**该构建的配置 / Build configuration [文件，`sources/BUILD_CONFIG.txt` 与 `packaging/ffmpeg/README.md`]：**

- `--enable-gpl --enable-libx264` ✅（整体 GPL-2.0-or-later）
- `--enable-version3` ❌ **未使用**；`--enable-nonfree` ❌ **未使用**
- `--disable-everything --disable-autodetect --disable-network`，仅启用 SubRec 用到的编码器（`aac`、`h264_nvenc`、`h264_amf`、`h264_qsv`、`libx264`；测试组件开启时另有 `pcm_s16le`/`rawvideo`）、解码器（`rawvideo`/`mjpeg`/`h264` 及 PCM；测试组件开启时另有仅供测试的 `wrapped_avframe` 和 `aac`）、`mp4` 封装器、`dshow` 输入设备（测试组件开启时另有 `lavfi`）、`file` 协议及少数滤镜（含屏幕采集用的 `ddagrab`/`hwdownload`，均为 LGPL 代码；每项在 `packaging/ffmpeg/README.md` 中附代码出处）。测试组件由 `SUBREC_FFMPEG_TEST_COMPONENTS` 控制：**脚本默认 `1`（本地与 PC2 的测试构建含有它们）；CI 的 `ffmpeg` 任务在 `windows-build.yml` 中显式设为 `0`，因此发布包不含 `aac` 解码器**，也不含 `wrapped_avframe`、`lavfi`、`sine`/`color` 滤镜、`wav`/`matroska`/`nut`/`mov` 解复用器和 `null`/`nut` 封装器。CI 用 `ffmpeg.exe -decoders` 校验包内 FFmpeg 没有 `aac` 解码器（有则构建失败）；`BUILD_CONFIG.txt` 中记录 `test_components=` 的值，CI 不检查该值本身。
- `--enable-shared --disable-static`（共享库，动态链接；其它依赖静态链接）
- 交叉编译 `x86_64-w64-mingw32`，`--extra-version=subrec-gpl`

**与 GPLv3 的兼容性 / Compatibility with GPLv3：**

- 本项目（GPL-3.0）+ FFmpeg（GPL-2.0-or-later，含 x264 GPL-2.0-or-later）动态链接：**兼容**，合并作品按 GPL-3.0 发布（“or later” 允许升级到 GPLv3）。该 FFmpeg 未启用 nonfree，因此**可合法再分发**。
- **分发义务 / Obligations when distributing binaries：** 若发布的压缩包/安装包**包含** FFmpeg DLL，必须随二进制提供（或书面承诺提供）**对应源码**：FFmpeg（commit `8ae0b349`）、x264 及其它被打入的组件的源码、构建脚本与完整 configure 配置，以及 GPL 许可证文本——这些已全部在 `sources/` 与包内 `licenses/ffmpeg/` 中。**仅发布源码、让用户自行提供 FFmpeg 时，本项目不分发 FFmpeg。** 维护者在发布前仍须确认 `sources/` 完整（CI 已自动检查）。
- 若项目选择 **GPL-3.0-only**：与 GPL-2.0-or-later 的 FFmpeg 组合没有问题。因本构建未使用 `--enable-version3`，FFmpeg 部分本身不要求 GPLv3。

**与“GPLv3 + 商业授权”的兼容性 / Compatibility with dual-licensing：**

- ❌ **该 FFmpeg 构建（含 x264）不能随闭源商业版本分发。** 项目方对 FFmpeg/x264 等不拥有版权，CLA 无法让其可重新授权。
- 商业版本的可行路径 / Paths for a commercial edition：
  1. 改用 **LGPL 构建**的 FFmpeg（`packaging/ffmpeg` 的 `lgpl` 变体：不启用 `--enable-gpl`，仅动态链接，保留用户替换 DLL 的能力，附 LGPL 文本与源码获取方式）；**软件 H.264 编码需另寻来源**（`libx264` 路径在 LGPL 构建里不可用）：依赖 NVENC/AMF/QSV，加上 Windows Media Foundation `h264_mf` 回退（需改 `encoder/ffvencoder.cpp:301-306` 并测试），或 OpenH264 变体（`lgpl-openh264`，另有专利问题）。这两个变体尚未运行过。
  2. 向 x264 LLC 取得 **x264 商业授权**。
  3. 开源版与商业版分别维护不同的 FFmpeg 构建。
- 专利（非版权问题，需专业意见）：H.264 / AAC 等编码格式涉及专利池（如 Via LA 等）。LGPL/GPL 授权**不**授予专利许可。SubRec 产品本身只编码 AAC、不解码；测试组件开启时（脚本默认，本地与 PC2 的测试构建）FFmpeg DLL 也含原生 `aac` **解码器**，该解码器同样属于 AAC 专利池覆盖的范围。CI 的发布构建以 `SUBREC_FFMPEG_TEST_COMPONENTS=0` 构建，不含该解码器（同时去掉 `wrapped_avframe` 解码器、`lavfi`、`mov`/`nut`/`wav`/`matroska` 解复用器等测试组件，因此仓库内依赖它们的测试无法对发布构建运行，需用默认构建跑），并由 CI 校验 `aac` 解码器不存在。发布包仍含 `aac` **编码器**，AAC 编码相关的专利问题不因此消除。

## 2. Qt 6

**证据 [文件]：**`CMakeLists.txt`：`find_package(Qt6 COMPONENTS Quick Qml Multimedia Widgets Gui)`，`qt_standard_project_setup(REQUIRES 6.5)`；各子模块 `target_link_libraries` 使用 `Qt6::Core/Gui/Widgets/Qml/Quick/Multimedia`；预设与 CI 使用 Qt **6.8.0** MinGW 64 位。QML 导入：`QtQuick`、`QtQuick.Controls`（含 `Material` 样式）、`QtQuick.Layouts`、`QtQuick.Window`、`QtQuick.Effects`、`Qt.labs.folderlistmodel`（旧界面 `qml/cuttingpage.qml`；`Qt.labs.platform` 已不再使用，文件夹选择改用 `QtQuick.Dialogs`，见 b020f9d）。源码另使用 `QOpenGLShaderProgram/QOpenGLFunctions`（Qt Gui）、`QQuickFramebufferObject`（Qt Quick）、`QAudioOutput/QAudioDevice`（Qt Multimedia）。

| Qt 模块 / Module | 用途 | 开源许可（Qt 6）[知识] |
| --- | --- | --- |
| Qt Core | 基础类、线程、文件 | LGPL-3.0 / GPL-2.0 / GPL-3.0 / 商业 |
| Qt Gui（含 QOpenGL*） | 窗口、OpenGL | 同上 |
| Qt Widgets | `QApplication`（`main.cpp` 引用） | 同上 |
| Qt Qml | QML 引擎 | 同上 |
| Qt Quick（含 Controls 2、Layouts、Window、Effects、Material 样式） | 界面、`QQuickFramebufferObject` 预览 | 同上 |
| Qt Multimedia | 音频输出/设备 | 同上（Qt 6.5+ 的 Windows 版本使用基于 FFmpeg 的后端，其自带的 FFmpeg 为 **LGPL 构建**，与本项目所用的 GPL FFmpeg 是**两套独立库**；需确认两套 DLL 名称/版本不冲突，并在发布物中分别注明） |
| `Qt.labs.folderlistmodel` | 文件列表（旧界面“视频”页 `qml/cuttingpage.qml`） | 同上（实验性 labs 模块，API 可能变动） |
| Qt 内部捆绑的第三方代码（libpng、libjpeg、zlib、freetype、harfbuzz 等） | 随 Qt DLL 分发 | 各自许可，需在发布物中带上 Qt 的第三方声明 |

**未使用**（因此不触发）的 GPL-only/商业-only Qt 附加模块 [知识]：如 Qt Charts、Qt Data Visualization、Qt Virtual Keyboard、Qt Quick 3D Physics 等。如果将来引入，必须重新核对其许可证（这些模块可能仅提供 GPLv3 或商业授权，将直接阻断闭源商业版本）。

新界面（`SUBREC_BUILD_NEW_UI=ON`，CI 发布包所用构建）另导入 `QtQuick.Shapes`（`ui/qml/components/CaptionGlyph.qml`）、`QtQuick.Controls.Basic`、`QtQuick.Dialogs`；旧界面另导入 `QtCore`、`QtQuick.Dialogs`。这些都属于 Qt 6.8.0 自带模块（qtdeclarative / qtbase），许可同下表。

**与 GPLv3 的兼容性：** LGPL-3.0 / GPL-3.0 的 Qt 与 GPL-3.0 项目**兼容**。以动态库（官方 `mingw_64` 包为共享库）方式分发，附 GPL-3.0 与 LGPL-3.0 文本及 Qt 声明——发布包内的 `licenses/qt/` 已包含这些材料，见 §7。**不要选 GPL-2.0-only 作为项目许可证**（Qt 的 GPL-3.0/LGPL-3.0 组合与之冲突）。

**与“GPLv3 + 商业授权”的兼容性：**

- 开源版本：没有问题。
- 商业（闭源）版本两条路：
  1. **使用 LGPL-3.0 的 Qt**：必须**动态链接**；随附 LGPL-3.0 文本与版权声明；允许用户替换/重新链接 Qt 库（LGPLv3 含 anti-tivoization 条款）；**不得**用商业条款禁止逆向工程以调试对 Qt 的修改；显著声明使用了 Qt。需由律师核对分发形式（安装包/便携 zip）。
  2. **购买 Qt 商业授权**：按开发者计费，条款与限制需另行核对。
- Qt 的商业授权**不会**自动解决 FFmpeg/x264 的 GPL 问题，两者是独立的。

## 3. 其它被构建链接、随包分发或在仓库中的组件

| 组件 | 位置 / 证据 | 许可证 | 状态与兼容性 |
| --- | --- | --- | --- |
| MinGW-w64 运行库（`libstdc++-6.dll`、`libgcc_s_seh-1.dll`、`libwinpthread-1.dll`） | `CMakeLists.txt` 在构建后复制并安装（MinGW 构建时） | libstdc++/libgcc：GPL-3.0 **+ GCC Runtime Library Exception**；winpthreads：MIT/ZPL 类宽松许可 [知识] | 因有 Runtime Exception，可随闭源/开源程序分发；GPL 项目无冲突。需附许可证文本：发布包的 `licenses/mingw-runtime/` 由 CI 从工具链的 `licenses/` 目录原样复制（见 §7）。DLL 本身不在仓库中，由构建机提供。 |
| **AMD AMF / NVIDIA NVENC / Intel QSV 运行时** | 通过 FFmpeg 编码器名 `h264_amf/h264_nvenc/h264_qsv` 调用（`encoder/ffvencoder.cpp`） | 驱动由用户机器的 GPU 厂商提供 | 不随本项目分发，无再分发问题。 |
| **screen-capture-recorder / virtual-audio-capturer**（第三方 DirectShow 组件） | `capture/dshow_capture_backend.cpp`、`recorder/ffrecorder_p.h` 以设备名 `video=screen-capture-recorder`、`audio=virtual-audio-capturer` 引用 | 未验证 [需核查上游许可证] | **不在仓库内**；用户自行安装。README 已说明。请勿在未核对许可证前把它们打进安装包。 |
| **`reference/ffmpeg-fftools/ffmpeg_mux.c`** | 892 行；FFmpeg `fftools/ffmpeg_mux.c` 的整文件原样拷贝，**逐字节未改**；不参与编译（任何 CMake 目标都未引用）；说明见同目录 [`NOTICE.md`](reference/ffmpeg-fftools/NOTICE.md)。**与 FFmpeg n8.0.3（commit `8ae0b349`）的 `fftools/ffmpeg_mux.c` 逐字节相同**（已用 `diff` 核对，0 差异）；**未**与其它版本（如最初开发所用的快照 `37064b2d16`）比对，所以不知道它最初拷自哪个版本——相同内容可能也存在于相邻版本 | **LGPL-2.1-or-later**，版权人为 FFmpeg 项目贡献者；文件头 “This file is part of FFmpeg … GNU Lesser General Public License … version 2.1 or later” | **不是本项目作者的代码。** 原版权头保持不变；许可证文本见 [`LICENSES/LGPL-2.1.txt`](LICENSES/LGPL-2.1.txt)；仅作设计对照参考；商业版分发包不要包含它；[`CLA.md`](CLA.md) 不覆盖它，不接受对它的修改性贡献。LGPL-2.1-or-later 允许按 GPL 条款再分发，放在 GPLv3 仓库没有文件层面的冲突。它引用的 `ffmpeg.h`、`ffmpeg_mux.h`、`ffmpeg_utils.h`、`sync_queue.h` 是 FFmpeg 内部头，所以也无法单独编译。 |
| 图标 `icons/*.png`（12 个） | `res.qrc` 嵌入可执行文件 | **本项目自有作品**，GPL-3.0（由项目维护者本人制作） | 不是第三方材料；和代码一样适用 GPL-3.0 与 `CLA.md`。 |
| **iconfont.cn「Ant Design 官方图标库」图标** `ui/icons/*.svg`（25 个，新界面） | 来源 <https://www.iconfont.cn/collections/detail?cid=9402>（创建者显示为"竹尔"）；在网页上选 25 个、按"下载素材 → SVG"导出，原包 `icon_04s7m1r40avc.zip`，SHA256 `d897e249571c75b6978216f37850c75796dbff1a08992a8fd9a2a9c4375837da`；经离线脚本规范化（24×24、viewBox 1024、`fill="currentColor"`，path 几何未改），`ui/files_zcode.cmake` 登记为 `SubRec.Ui` 模块资源，仅 `SUBREC_BUILD_NEW_UI=ON` 的构建嵌入可执行文件。来源、映射、hash 见 [`ui/icons/ICONS_SOURCE.md`](ui/icons/ICONS_SOURCE.md) | **未取得完整许可文本**。下载包内没有许可文件；唯一依据是集合页评论区的非正式回复（创建者对"可以用作商业吗？"答"可以的"）。**不得标为 MIT / GPL / ISC 或其他许可** | **第三方材料，许可未解决。** 署名、修改、再分发条件都未知；**与 GPL-3.0 程序一起分发的兼容性风险没有解决**。维护者已知悉上述情况，决定**接受该风险**，允许在预发布中分发含新界面的构建（CI 发布包 `SubRec-win64.zip` 现为新界面构建）。这是维护者的风险决定，**不表示已取得许可**，也不构成任何法律判断；取得书面许可或换成许可明确的图标仍是待办（见 §5 第 7 条）。 |
| **程序图标（AI 生成）** `packaging/installer/SubRec.ico` | 程序图标由 AI 图像模型 gpt-image-2.5（经维护者自己的 CLIProxyAPI 调用）于 2026-11-12 生成。AI 生成图像的版权状态可能不明确。 提示词与原图记录见下文及 `packaging/installer/icon/README.md`；生成 256/48/32/16 四尺寸，用于 exe、安装器、卸载入口及快捷方式 | AI 图像的版权状态可能不明确，不声称已由第三方授予某一开源许可 | 维护者选择 cand1，红色圆角方块加白色粗体“字”；不使用 iconfont 作为程序图标。新界面图标本身的既有风险说明保持有效。 |
| **Inno Setup 6 运行代码** | setup.exe 与 unins000.exe 含其运行代码；CI 固定 6.7.1，许可从相同编译器安装目录 `License.txt` 原样复制 | **已核实（协调方，2026-11-12）**：宽松许可允许商用和再分发，须保留版权、许可条款并遵守来源及修改标识要求；<https://jrsoftware.org/files/is/license.txt> | 商业许可页 <https://jrsoftware.org/isorder.php> 写明 “It is not strictly required”，购买非强制。实际 Windows 编译尚未验证。 |
| **Inno 简体中文翻译** `ChineseSimplified.isl` | 官网列为 official，维护者 Zhenghan Yang，6.5.0+；固定 issrc 提交 `6ef32198ef1f7b7b375cd4b6b90896c2a58eb4c2` 原文件，字节与作者头保持不变 | **已核实并补齐（协调方，2026-11-12）**：同提交 issrc license.txt 原文附在 `ChineseSimplified.LICENSE.txt`；维护者另有 MIT 许可翻译仓库链接 | Inno 6.7.x 不随包附带此翻译，故存入仓库；实际与 6.7.1 编译待验证。完整 URL、SHA256 及许可见 [`packaging/installer/THIRD_PARTY_SOURCES.md`](packaging/installer/THIRD_PARTY_SOURCES.md)。 |
| 字体 | QML 指定 `Segoe UI` | Microsoft 系统字体，未随包分发 | 不随包分发则无问题；不要把字体文件加入发行包。 |

## 4. 构建工具与 CI（不随成品分发）

CMake（BSD-3）、Ninja（Apache-2.0）、MinGW-w64 GCC（GPL，有 Runtime Exception）、`tools/*.ps1`（自有脚本）。CI（`.github/workflows/windows-build.yml`）使用的 GitHub Actions（`actions/checkout`、`actions/upload-artifact`、`jurplel/install-qt-action`、`actions/download-artifact`、`actions/setup-python`）为各自许可，仅在 CI 使用。

安装器新增构建工具 Inno ISCC（固定版本 6.7.1，协调方于 2026-11-12 核实 Chocolatey 包版本），通过 Chocolatey 安装；
Pillow 仅用于离线生成 ICO，不随成品分发。Inno 的安装/卸载运行代码会随成品分发，
因此其许可不能只归入构建工具，已在 §3 / §7 登记。独立 Release 作业使用 GitHub CLI，
只有它授予 `contents: write`；构建作业保持 `contents: read`。

## 5. 发布前待办 / Pre-release checklist

1. 决定项目许可证写法：`GPL-3.0-only` 还是 `GPL-3.0-or-later`（“or-later” 需所有版权人同意）。
2. 为发行包中包含的 FFmpeg 二进制准备**对应源码**：已决定**随发布包附带**（`sources/`，由 `packaging/ffmpeg/collect-sources.sh` 生成，见 §1），CI 自动检查完整性。发布前仍需：在 CI 上跑通一次完整构建并检查 `sources/BUILD_CONFIG.txt`、确认 libvpl/OpenH264 固定值为提交 id、人工抽查包内 `licenses/ffmpeg/` 与 `sources/`。
3. 为**商业版本**规划 LGPL 构建的 FFmpeg 与替代的软件编码方案，或购买相应商业授权；核对 H.264/HEVC/AAC 专利风险。
4. 为 Qt 在商业版本中的 LGPL 合规（动态链接、可替换、声明）或商业授权做决定。
5. 核查 `screen-capture-recorder` / `virtual-audio-capturer` 的许可证后再决定是否在文档中推荐或打包。
6. 所有 [知识] 标记项以上游当前许可证为准，逐项核对后再对外声明。
7. 新界面图标（iconfont.cn Ant Design 官方图标库，§3）：通过合适渠道向作者取得书面许可，确认商用、修改、署名和随 GPL-3.0 程序再分发的条件；或换成许可明确的图标。**许可目前仍未解决**；维护者已决定接受该风险，允许在预发布中分发含新界面（`SUBREC_BUILD_NEW_UI=ON`）的构建，CI 的发布包已改为新界面构建。此决定不代表许可问题已解决，本条仍未完成。
   *(English)* The license of the new interface's icons is still unresolved. The maintainers have decided to accept that risk and allow pre-release distribution of new-interface builds; this is not a license grant and this item stays open.
8. 在最终仓库目录上运行免费扫描器（见 §6 末尾），并由维护者确认“是否曾整体粘贴过开源项目的文件/函数”。
9. Qt 源码：发布包只附 Qt 源码的下载地址（The Qt Company 的 download.qt.io / code.qt.io，见 §7），未随包附带 Qt 源码，也未提供书面源码提供承诺。维护者需确认这种方式是否满足 LGPL-3.0 / GPL-3.0 对随包 Qt 二进制（含 Qt Multimedia 自带的 LGPL FFmpeg DLL）的源码提供要求，必要时改为随包或自行托管源码。

10. 安装器：协调方已于 2026-11-12 核实 Inno / Chocolatey 版本与许可，并提供上游中文翻译及许可原文；
    仍需审阅中英 NOTICE，完成 [Windows 安装器发布验收](docs/WINDOWS_INSTALLER_RELEASE.md)。
    程序图标改用 AI 生成图像，版权状态可能不明确；新界面图标仍维持 §5 第 7 条的原有说明与预发布限制。

11. 流式草稿模型（Paraformer，§8）：许可已于 2026-12-16 定稿，法务复核已批准，模型不随包、按需下载。
    安装器的 `packaging/installer/NOTICE.txt` 与 ASR 组件的 `packaging/licenses/asr/NOTICE.txt` 目前只写了「SenseVoice 不随包」，
    **还没有**写流式模型对应的那一行（「流式 Paraformer 不随包，用户接受 Apache-2.0 + FunASR Model License 1.1 后由 ModelManager 下载」）。
    这两份是打包材料，改动需另行批准，然后在正式发布前补上。本文 §8 已是完整记录；应用内许可对话框已展示两份全文和署名。

## 6. 整块拷贝检测 / Wholesale-copy check

**前提：** 项目代码仅由维护者本人及 AI 工具编写，没有他人代码。检测的是：从 FFmpeg（含 fftools、ffplay）、OpenCV 等项目**整文件或整段粘贴**进来的代码。

| 项目 | 结果 |
| --- | --- |
| `reference/ffmpeg-fftools/ffmpeg_mux.c`（892 行） | **整文件原样拷贝**自 FFmpeg `fftools/ffmpeg_mux.c`，保留原头，见 §3。不参与编译。 |
| 第一方会被编译的源码（`capture decoder demuxer encoder event filter muxer opengl queue recorder render resampler thread timer qml shaderSource tests tools main.cpp`） | 无外来版权/许可证头；与 `ffmpeg_mux.c`、FFmpeg 头文件（4.3 与 2025 版）及 OpenCV 头文件按规范化行（≥45 字符）比对 **0 行重叠**；12 词元滑窗只命中通用写法（`if (ret < 0) return ret;`、`av_packet_unref/av_frame_free` 调用序列）；无 fftools 内部类型/标识符；无超长行或大型数值表。**未发现整块拷贝。** |
| ffplay “参考”注释（`recorder/ffaudiosampler.{h,cpp}`、`qml/AudioVisualizer.qml`） | 实现是环形缓冲 + RMS + dB + QML Canvas，属算法思路参考，**未见 ffplay 代码粘贴**。风险低。ffplay 为 LGPL-2.1+。 |
| 着色器、图标 | `shaderSource/source.{frag,vert}` 是常见 YUV→RGB 写法，无外来头；`icons/*.png` 为维护者本人制作（§3）；`ui/icons/*.svg` 是 iconfont.cn「Ant Design 官方图标库」图标（许可未明确，§3），属已登记的第三方材料。 |

**局限：**

1. 启发式文本比对，**只与当时本机已有的文本**（FFmpeg/OpenCV 头文件和 `ffmpeg_mux.c`）对照。未联网；没有 Qt、FFmpeg `.c` 源码、ffplay.c 等上游源码，**无法证明与它们没有相似**。
2. AI 生成的代码可能“长得像”某开源项目（模型复现常见写法），文本比对不一定能发现，版权状态也可能不明；这是“仅本人 + AI”模式下的主要剩余风险，建议请律师意见并核对所用 AI 工具的服务条款。
3. 把某函数“改写成自己的”不一定摆脱版权义务；如维护者记得照搬过某文件的结构或大段逻辑，请按来源许可证处理或重写。

**建议的补充检查（免费）：** 对本仓库运行 [ScanCode Toolkit](https://github.com/aboutcode-org/scancode-toolkit)（许可证与版权检测）和/或 [FOSSology](https://www.fossology.org/)；对仍有疑虑的文件重写或删除。

## 7. 发布包内的许可材料 / License material in the release package

CI（`.github/workflows/windows-build.yml`）打包的是新界面构建 `build/ci-new-ui`（`SUBREC_BUILD_NEW_UI=ON`，与旧界面发布构建相同的 `SUBREC_STRIP_TEST_HOOKS=ON`）。`SubRec-vX.Y.Z-beta-win64-portable.zip` 与同版本安装器共享 `dist/SubRec`，内含以下许可材料：

| 包内路径 / Path | 内容 | 来源 / Source of the text |
| --- | --- | --- |
| `LICENSE.txt` | SubRec 的 GPL-3.0 | 仓库 `LICENSE`（FSF 官方文本，未改） |
| `THIRD_PARTY_LICENSES.md` | 本文 | 仓库 |
| `SOURCES.txt` | 源码获取说明：SubRec 仓库与提交、FFmpeg 对应源码在包内 `sources/`、Qt 与 MinGW 源码地址 | 仓库 [`packaging/licenses/SOURCES.txt`](packaging/licenses/SOURCES.txt)，CI 在末尾追加仓库地址、提交与 Qt 版本 |
| `licenses/ffmpeg/` | FFmpeg、x264 等的许可证 | FFmpeg 构建产物 `share/subrec-ffmpeg/licenses`（上游原文件） |
| `sources/` | FFmpeg 等的完整对应源码（§1） | `collect-sources.sh` |
| `licenses/qt/NOTICE.txt` | Qt 声明：Qt 6.8.0 MinGW 64 位官方二进制、按 LGPL-3.0 使用、动态链接、未修改；Qt Multimedia 自带的 LGPL FFmpeg DLL；Qt 源码地址 | 仓库 [`packaging/licenses/qt/NOTICE.txt`](packaging/licenses/qt/NOTICE.txt)（说明文字，非法律文本） |
| `licenses/qt/LGPL-3.0.txt` | GNU LGPL v3 | 仓库 [`LICENSES/LGPL-3.0.txt`](LICENSES/LGPL-3.0.txt)：FSF 发布的 LGPL v3 文本（<https://www.gnu.org/licenses/lgpl-3.0.txt>），原样复制自 Debian `base-files` 的 `/usr/share/common-licenses/LGPL-3`（`LICENSES/LGPL-2.1.txt` 与 `LICENSE` 也与该处对应文件逐字节相同）；未联网与 gnu.org 逐字节比对 |
| `licenses/qt/GPL-3.0.txt` | GNU GPL v3（LGPL-3.0 以其为基础） | 仓库 `LICENSE`，原样复制 |
| `licenses/qt/sbom/*.spdx` | Qt 各模块及 Qt 内部第三方代码的许可信息 | CI 上 Qt 安装目录 `$QT_ROOT_DIR/sbom/`（The Qt Company 随 Qt 6.8.0 提供的 SPDX 文件，原样复制） |
| `licenses/mingw-runtime/NOTICE.txt` | `libstdc++-6.dll`、`libgcc_s_seh-1.dll`、`libwinpthread-1.dll` 的说明与源码地址 | 仓库 [`packaging/licenses/mingw-runtime/NOTICE.txt`](packaging/licenses/mingw-runtime/NOTICE.txt) |
| `licenses/mingw-runtime/{gcc,mingw-w64,winpthreads}/` | GPL-3.0、GCC Runtime Library Exception 3.1、mingw-w64 运行库与 winpthreads 许可 | CI 上 MinGW 工具链目录 `$IQTA_TOOLS/mingw1310_64/licenses/`，原样复制；同目录 `build-info.txt` 复制为 `toolchain-build-info.txt` |

CI 检查：Qt SBOM、MinGW 许可文件缺失时，tag 构建失败，其它构建在包内写 `licenses/INCOMPLETE-DO-NOT-DISTRIBUTE.txt`；windeployqt 按 `ui/qml` 与 `qml` 两处扫描 QML 导入，并检查 `QtQuick.Shapes` 等模块已部署。Qt 源码只给出下载地址，未随包附带（见 §5 第 9 条）。新界面图标的许可仍未解决（§3、§5 第 7 条）。
The package is the new-interface build. Qt (LGPL-3.0 / GPL-3.0 texts, notice, Qt's own SBOMs) and MinGW-w64 runtime license material are under `licenses/`; license texts are copied unmodified from the repository or from the CI's Qt / MinGW installation. `SOURCES.txt` explains where the source of every component is. The new interface's icon license is still unresolved.


安装器新增材料（2026-11-12 已补齐中文翻译和许可归档，来源见安装器记录）：

| 包内路径 | 内容与来源 |
| --- | --- |
| `licenses/inno-setup/LICENSE.txt` | 固定版本 Inno 安装目录 `License.txt` 原样复制；协调方已核实上游许可，实际编译器随附文本仍在构建时检查 |
| `licenses/inno-setup/ChineseSimplified.isl`、`ChineseSimplified.LICENSE.txt` | 固定 issrc 提交的原翻译及来源/许可归档，已补齐并核对 SHA256 |
| `licenses/inno-setup/THIRD_PARTY_SOURCES.md` | 本项目记录的来源、核实状态及缺失说明，非许可证 |
| `NOTICE.txt`、`SubRec.ico`（安装器额外安装） | 中英许可/源码信息页；AI 图像模型 gpt-image-2.5 经维护者自己的 CLIProxyAPI 于 2026-11-12 生成的程序图标，AI 图像版权状态可能不明确 |

`appSubRec.exe` 在 Windows 构建中也嵌入同一 ICO，因此绿色版同样使用该 AI 生成程序图标。
安装器中的 `sources/` 固定安装不可取消，Release 另附同源源码 zip，`SHA256SUMS.txt` 覆盖
安装器、绿色版与源码附件。程序、安装器、卸载器均不签名，签名以后再议。


程序图标由 AI 图像模型 gpt-image-2.5（经维护者自己的 CLIProxyAPI 调用）于 2026-11-12 生成。AI 生成图像的版权状态可能不明确。
提示词为：

> Flat minimal app icon for a Windows screen-recording and subtitle app called SubRec (字录). Rounded square tile filled solid red #DC2626, full bleed, no background outside the tile except transparent/white. Bold thick white simplified Chinese character "字" centered. No text other than the character, no gradients, no shadows, no fine details, high contrast, must stay legible at 16x16 pixels.

源图与原提示词分别保存在 `packaging/installer/icon/subrec-icon-source.png` 和
`packaging/installer/icon/prompt_base.txt`。本次新增的第三方整文件拷贝还包括上表翻译及
许可原文；§6 的原始整块拷贝检查为此前审计记录，不涵盖此次新增的安装器材料。


## 8. 可选 Windows ASR 组件 / Optional Windows ASR bundle

以下记录来自已下载资产及原许可的离线核验。CI 接入不在第一阶段；当前发行 payload 可无 `asr/`。

| 组件 | 版本 / 许可 | 分发状态 |
| --- | --- | --- |
| sherpa-onnx | v2.0.2 / Apache-2.0 | 可选 MSVC `/MT` C API 宿主运行库 |
| onnxruntime | 1.28.2 / MIT | 官方 sherpa 完整包内 DLL |
| Silero VAD | v6.2.3 / MIT | 仅预留，S0 A/B 批准后再选实际随包文件 |
| SenseVoice-Small | FunASR Model License 1.1 | **不随包**；ModelManager 下载前要求接受许可 |
| Paraformer 流式草稿模型 `streaming-paraformer-bilingual-zh-en-int8`（实验性，默认关闭） | Apache-2.0（HF 导出包卡片）+ FunASR Model Open Source License v1.1（上游权重），两者同时遵守 | **不随包**；用户在设置里打开开关并接受两份许可后，ModelManager 才从锁定的 commit 下载。许可已定稿，见下方「Streaming draft model」及 [`docs/subtitle/g1-stream-model-decision.md`](docs/subtitle/g1-stream-model-decision.md) |

固定资产、许可原文及来源（SHA256 均为文件值，另标的 git blob SHA 除外）：

```text
ASR optional bundle / 可选 ASR 组件（M1 phase 1, 2026-11-25）
    SUBREC_ASR_WITH_SHERPA defaults OFF; no MSVC CI job is added in phase 1.
    Only an explicitly assembled asr/ payload ships the C API host and runtime.
    sherpa-onnx v2.0.2 (Apache-2.0), Windows x64 shared-MT Release no-tts FULL:
        Source: https://github.com/k2-fsa/sherpa-onnx/tree/v2.0.2
        Package: https://github.com/k2-fsa/sherpa-onnx/releases/download/v2.0.2/sherpa-onnx-v2.0.2-win-x64-shared-MT-Release-no-tts.tar.bz2
        Size: 26,896,305 B; SHA256: 6a71d5ef016e544026d6505486d9fa42177ad989238adc6e4bd2eebfb6947416
        Verified file digest matches GitHub API; official checksum.txt omits Windows tar.bz2.
    onnxruntime 1.28.2 (MIT; Copyright (c) Microsoft Corporation):
        Source: https://github.com/microsoft/onnxruntime/tree/v1.28.2
        DLL ProductVersion/FileVersion: 1.28.2. Distributed inside the package above;
        the archive SHA256 covers it; no separate DLL SHA256 is claimed.
    Runtime allowlist: asr/subrec-asr.exe, sherpa-onnx-c-api.dll, onnxruntime.dll,
        onnxruntime_providers_shared.dll. Include providers_shared defensively:
        present in the official package, small, not an onnxruntime load-time import.
        Exclude C++ API DLL, all sherpa CLI tools, headers and import libraries.
    Silero VAD v6.2.3 (MIT; Copyright (c) 2020-present Silero Team):
        Source: https://github.com/snakers4/silero-vad/tree/v6.2.3
        Model: https://raw.githubusercontent.com/snakers4/silero-vad/v6.2.3/src/silero_vad/data/silero_vad.onnx
        Size: 2,327,524 B; file SHA256: 1a153a22f4509e292a94e67d6f9b85e8deb25b4988682b7e174c65279d8788e3
        Git blob SHA: 80c5592ef1f4c9ede3e357bbd02eb863358a6a9d (NOT file SHA256).
        RESERVED ONLY: the file that actually ships is not selected until S0 A/B
        is approved (decision 10). Default assembly copies no VAD. Explicit
        --vad v6.2.3 verifies SHA256 before copying as asr/silero_vad.onnx.
        Do not track v6.3/master. This phase does not finalize the installer VAD.
    sherpa v4-series Silero (MIT) is S0 A/B ONLY, NOT the installer default:
        https://github.com/k2-fsa/sherpa-onnx/releases/download/asr-models/silero_vad.onnx
        Size: 643,854 B; SHA256: 9e2449e1087496d8d4caba907f23e0bd3f78d91fa552479bb9c23ac09cbb1fd6
    SenseVoice-Small int8 is NOT shipped. ModelManager downloads it only after
        FunASR Model License 1.1 acceptance:
        https://github.com/modelscope/FunASR/blob/main/MODEL_LICENSE
    Original license texts (licenses/asr/; unchanged, plus a SubRec bundle NOTICE):
        sherpa-onnx.LICENSE (Apache-2.0, 2.0.2): https://raw.githubusercontent.com/k2-fsa/sherpa-onnx/v2.0.2/LICENSE
        11,358 B; SHA256: cfc7749b96f63bd31c3c42b5c471bf756814053e847c10f3eb003417bc523d30
        onnxruntime.LICENSE (MIT, 1.28.2): https://cdn.jsdelivr.net/gh/microsoft/onnxruntime@v1.28.2/LICENSE
        1,073 B; SHA256: 2f07c72751aed99790b8a4869cf2311df85a860b22ded05fa22803587a48922c
        silero-vad.LICENSE (MIT, 6.2.3): https://raw.githubusercontent.com/snakers4/silero-vad/v6.2.3/LICENSE
        1,075 B; SHA256: 2e63e9a38b6e8fc0c7bc37ce174caca1862870856c6daf5697cfb785e925520b
    Provenance: previously fetched originals in pkgC-verify-win/licenses-src/;
        copied byte-for-byte into packaging/licenses/asr/ after offline verification.
        For onnxruntime, github.com/microsoft/onnxruntime and raw.githubusercontent.com
        returned 404 from the fetching network; jsDelivr served the v1.28.2 text.
        This phase does not claim new online verification. The assemble script copies
        all three LICENSE files and NOTICE.txt, including Silero's license without VAD.
    清单与实现：packaging/asr/manifest.json；asr/ 缺席时现有打包流程保持兼容。
    VAD 仅预留 v6.2.3，实际随包文件等 S0 A/B 批准；SenseVoice 不随包。
```

```text
Streaming draft model / 流式草稿模型（G1 option 2; license finalized 2026-12-16, T23 prep）
    Model: streaming-paraformer-bilingual-zh-en-int8 (SubRec model id; model name kept, not renamed).
        Experimental live-draft channel only; final subtitles remain SenseVoice.
        Off by default (asr/streamModelId empty). NOT shipped in any SubRec package,
        installer, portable zip or asr/ payload; no packaging script fetches it.
    Upstream weights (source of the model):
        Paraformer, ModelScope speech_paraformer_asr_nat-zh-cn-16k-common-vocab8404-online
        (organization damo, now iic; Alibaba Group, DAMO Academy / Tongyi Lab FunASR team),
        https://www.modelscope.cn/models/damo/speech_paraformer_asr_nat-zh-cn-16k-common-vocab8404-online/summary
        Model card license: Apache License 2.0. The FunASR repository MODEL_LICENSE
        (FunASR Model Open Source License, Version 1.1) covers FunASR open-source weights
        and their derivatives; SubRec complies with BOTH.
    ONNX export (what users download): k2-fsa / csukuangfj,
        https://huggingface.co/csukuangfj/sherpa-onnx-streaming-paraformer-bilingual-zh-en
        pinned to commit 8e40c43232a1c5c66c82111efc5820d3accca11b (HF card: apache-2.0);
        mirror https://hf-mirror.com/ with the same path and commit. Files are used unmodified:
        encoder.int8.onnx 165,462,184 B; SHA256 81a70226a8934e6ed92aa1d4fc486b428b5398e2f2619ed4897b7294cab90e9a
        decoder.int8.onnx  71,664,561 B; SHA256 f3cca9f77bb9d93c8fcbfb63ae617b6b1ee96818df3aa3b151c40658fe38594f
        tokens.txt             75,756 B; SHA256 59aba8873a2ed1e122c25fee421e25f283b63290efbde85c1f01a853d83cb6e6
        test_wavs/ of the export repository is never downloaded or redistributed.
    License texts shown before download (the user must accept both; acceptance is bound to
        "1.1:<MODEL_LICENSE SHA256>", so a changed text requires re-acceptance):
        FunASR MODEL_LICENSE v1.1: https://raw.githubusercontent.com/modelscope/FunASR/main/MODEL_LICENSE
            5,306 B; SHA256 7dba975a2069691db4992b0592d70828b330d2f8a30a71450f4e152a554e84f8
            (embedded as subtitle/models/FunASR-MODEL_LICENSE.txt)
        Apache License 2.0: full text embedded from packaging/licenses/asr/sherpa-onnx.LICENSE
            (SHA256 cfc7749b96f63bd31c3c42b5c471bf756814053e847c10f3eb003417bc523d30)
    Required attribution (MODEL_LICENSE 2.2: credit the source and authors, keep the model name);
        shown in the license dialog and kept in models.json:
        流式识别模型：Paraformer（speech_paraformer_asr_nat-zh-cn-16k-common-vocab8404-online），
        版权所有 © 阿里巴巴集团（达摩院 / 通义实验室 FunASR 团队），依据 FunASR Model Open Source
        License v1.1 及 Apache License 2.0 提供；ONNX 转换：k2-fsa / csukuangfj
        （sherpa-onnx-streaming-paraformer-bilingual-zh-en）
        Runtime: sherpa-onnx (k2-fsa), Apache-2.0, already listed above; no new DLL.
    NOTICE: the export repository has no LICENSE or NOTICE file, and sherpa-onnx master has no
        root NOTICE (HTTP 404 when checked, T13 8.1), so there is nothing further to reproduce
        under Apache-2.0 4(d).
    Obligations kept: do not modify the ONNX files; keep the model name; do not disparage the
        model in published comparisons (MODEL_LICENSE 4.2); before each release, check
        MODEL_LICENSE for revisions (clause 6) by comparing its SHA256 with the value above.
    Legal review: approved. User decision recorded 2026-12-16 (relayed by the coordinator):
        「法务复核为批准。推送也批准」. Basis: T13-S1-eval-report-G1.md section 8 (license check;
        open points were the clause 3 "reference and learning purposes" wording and card
        Apache-2.0 vs MODEL_LICENSE scope) and the G1 decision (on-demand download, user
        acceptance, attribution, not bundled). The approval covers this distribution method;
        bundling the model would need a new decision.
```
