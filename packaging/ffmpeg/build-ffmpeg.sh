#!/usr/bin/env bash
# Build the minimal FFmpeg that SubRec needs (Windows x64, shared DLLs) from pinned sources,
# by cross-compiling with MinGW-w64 on Linux (Ubuntu 24.04 is the reference host).
#
# Status: the "gpl" variant has been built successfully (Debian 13, GCC 14 mingw-w64 posix);
# warnings of that build are classified in BUILD_WARNINGS.md. The "lgpl" and "lgpl-openh264"
# variants have NOT been run; their option names taken from memory are marked "verify".
#
# Usage:
#   SUBREC_FFMPEG_VARIANT=gpl packaging/ffmpeg/build-ffmpeg.sh
#
# Environment:
#   SUBREC_FFMPEG_VARIANT          gpl (default) | lgpl | lgpl-openh264   (see README.md)
#   SUBREC_FFMPEG_TEST_COMPONENTS  1 (default) adds the few components SubRec's tests use
#   SUBREC_FFMPEG_WORK             work directory (default: ./_ffbuild)
#   JOBS                           parallel jobs (default: nproc)
#
# Result: $SUBREC_FFMPEG_WORK/out/ffmpeg-subrec-<variant>-win64/{bin,include,lib,share}
# (the layout cmake/SubRecFFmpeg.cmake expects for FFMPEG_ROOT; bin/ also holds ffmpeg.exe,
# the only program built). Then run
# collect-sources.sh to produce the GPL/LGPL corresponding source for the release package.
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=versions.env
source "$SCRIPT_DIR/versions.env"

VARIANT=${SUBREC_FFMPEG_VARIANT:-gpl}
WITH_TEST_COMPONENTS=${SUBREC_FFMPEG_TEST_COMPONENTS:-1}
WORK=$(mkdir -p "${SUBREC_FFMPEG_WORK:-$PWD/_ffbuild}" && cd "${SUBREC_FFMPEG_WORK:-$PWD/_ffbuild}" && pwd)
HOST=x86_64-w64-mingw32
JOBS=${JOBS:-$(nproc)}

SRC=$WORK/src          # git checkouts (pristine; archived by collect-sources.sh)
BLD=$WORK/build        # out-of-tree build directories
DEPS=$WORK/deps        # static dependencies (x264, libvpl, headers)
OUT=$WORK/out/ffmpeg-subrec-$VARIANT-win64
INFO=$OUT/share/subrec-ffmpeg

log() { printf '==> %s\n' "$*" >&2; }
die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }

case $VARIANT in
    gpl|lgpl|lgpl-openh264) ;;
    *) die "unknown SUBREC_FFMPEG_VARIANT '$VARIANT' (gpl | lgpl | lgpl-openh264)" ;;
esac

for tool in git make nasm pkg-config cmake ninja xz tar patch sha256sum "$HOST-gcc" "$HOST-g++" "$HOST-objdump" "$HOST-strip"; do
    command -v "$tool" >/dev/null || die "missing build tool: $tool (see README.md, 'Build host')"
done
if ! "$HOST-gcc" -v 2>&1 | grep -q 'Thread model: posix'; then
    log "warning: $HOST-gcc is not the posix-thread variant; libvpl (C++) may fail to build"
fi

mkdir -p "$SRC" "$BLD" "$DEPS" "$INFO"

# Only our own .pc files; never the build host's.
export PKG_CONFIG_LIBDIR=$DEPS/lib/pkgconfig
export PKG_CONFIG_PATH=

# --- fetch ----------------------------------------------------------------------------
# clone_ref REPO REF DIR [SPARSE_PATH...]
# Runs as an `if` condition, where `set -e` is off: every command must be chained with &&.
clone_ref() {
    local repo=$1 ref=$2 dir=$3; shift 3
    if [ $# -gt 0 ]; then
        git clone --quiet --depth 1 --filter=blob:none --sparse --branch "$ref" "$repo" "$dir" \
            && git -C "$dir" sparse-checkout set "$@"
    else
        git clone --quiet --depth 1 --branch "$ref" "$repo" "$dir"
    fi
}

# fetch NAME "REPO [MIRROR...]" REF COMMIT [SPARSE_PATH...]
# Shallow-clones REF and requires that HEAD is exactly COMMIT (a commit id, never an annotated
# tag object). A moved branch (x264 "stable") falls back to fetching COMMIT.
# A MIRROR is tried only when the clone before it fails; COMMIT is checked whichever one is used.
fetch() {
    local name=$1 repos=$2 ref=$3 commit=$4; shift 4
    local dir=$SRC/$name head repo
    if [ ! -d "$dir/.git" ]; then
        for repo in $repos; do
            log "clone $name $ref from $repo"
            if clone_ref "$repo" "$ref" "$dir" "$@"; then
                break
            fi
            log "warning: $name: cannot clone $repo"
            rm -rf "$dir"
        done
        [ -d "$dir/.git" ] || die "$name: no repository could be cloned ($repos)"
    fi
    # The repository really used (also right when the checkout is left from an earlier run).
    repo=$(git -C "$dir" remote get-url origin)
    head=$(git -C "$dir" rev-parse HEAD)
    if [ "$head" != "$commit" ]; then
        log "$name: $ref is at $head, fetching pinned $commit"
        git -C "$dir" fetch --quiet --depth 1 origin "$commit" \
            || die "$name: cannot fetch pinned commit $commit (server may not allow fetching by id)"
        git -C "$dir" checkout --quiet --detach "$commit"
        head=$(git -C "$dir" rev-parse HEAD)
    fi
    [ "$head" = "$commit" ] || die "$name: $ref resolves to $head, pinned $commit"
    [ -z "$(git -C "$dir" status --porcelain --untracked-files=no)" ] \
        || die "$name: tracked files are modified; the source must be pristine"
    printf '%s\t%s\t%s\t%s\n' "$name" "$repo" "$ref" "$head" >> "$INFO/sources.tsv"
}

: > "$INFO/sources.tsv"
fetch ffmpeg           "$FFMPEG_REPO"  "$FFMPEG_REF"  "$FFMPEG_COMMIT"
fetch nv-codec-headers "$NVCODEC_REPO $NVCODEC_MIRROR" "$NVCODEC_REF" "$NVCODEC_COMMIT"
fetch amf              "$AMF_REPO"     "$AMF_REF"     "$AMF_COMMIT" amf/public/include
fetch libvpl           "$LIBVPL_REPO"  "$LIBVPL_REF"  "$LIBVPL_COMMIT"
case $VARIANT in
    gpl)           fetch x264     "$X264_REPO"     "$X264_REF"     "$X264_COMMIT" ;;
    lgpl-openh264) fetch openh264 "$OPENH264_REPO" "$OPENH264_REF" "$OPENH264_COMMIT" ;;
esac

# --- SubRec patches ------------------------------------------------------------------
# The pinned checkout stays pristine (collect-sources.sh archives it). FFmpeg is built from
# an exported copy with packaging/ffmpeg/patches/*.patch applied in name order; the patch
# files are shipped next to the source archives and listed in patches.sha256.
FFSRC=$SRC/ffmpeg
: > "$INFO/patches.sha256"
shopt -s nullglob
patches=("$SCRIPT_DIR"/patches/*.patch)
shopt -u nullglob
if [ ${#patches[@]} -gt 0 ]; then
    FFSRC=$SRC/ffmpeg-patched
    log "apply ${#patches[@]} SubRec FFmpeg patch(es)"
    rm -rf "$FFSRC"
    mkdir -p "$FFSRC"
    git -C "$SRC/ffmpeg" archive --format=tar HEAD | tar -x -C "$FFSRC"
    for p in "${patches[@]}"; do
        patch -p1 --forward --batch --silent -d "$FFSRC" < "$p" || die "patch failed: $(basename "$p")"
        ( cd "$SCRIPT_DIR/patches" && sha256sum "$(basename "$p")" ) >> "$INFO/patches.sha256"
    done
fi

# --- dependencies (all static or header-only) -------------------------------------------
log "nv-codec-headers"
make -C "$SRC/nv-codec-headers" PREFIX="$DEPS" install >/dev/null

log "AMF headers"
mkdir -p "$DEPS/include/AMF"
cp -a "$SRC/amf/amf/public/include/." "$DEPS/include/AMF/"

log "libvpl (static dispatcher)"
cmake -S "$SRC/libvpl" -B "$BLD/libvpl" -G Ninja \
    -DCMAKE_SYSTEM_NAME=Windows -DCMAKE_SYSTEM_PROCESSOR=x86_64 \
    -DCMAKE_C_COMPILER="$HOST-gcc" -DCMAKE_CXX_COMPILER="$HOST-g++" -DCMAKE_RC_COMPILER="$HOST-windres" \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$DEPS" \
    -DBUILD_SHARED_LIBS=OFF -DBUILD_EXAMPLES=OFF -DINSTALL_EXAMPLES=OFF -DBUILD_TESTS=OFF
cmake --build "$BLD/libvpl" --parallel "$JOBS"
cmake --install "$BLD/libvpl"
# The static dispatcher is C++; make sure FFmpeg's configure check links libstdc++.
vplpc=$DEPS/lib/pkgconfig/vpl.pc
[ -f "$vplpc" ] || die "libvpl did not install $vplpc"
if ! grep -q -- '-lstdc++' "$vplpc"; then
    if grep -q '^Libs\.private:' "$vplpc"; then
        sed -i 's/^Libs\.private:.*/& -lstdc++/' "$vplpc"
    else
        echo 'Libs.private: -lstdc++' >> "$vplpc"
    fi
fi

if [ "$VARIANT" = gpl ]; then
    log "x264 (static, 8-bit 4:2:0 only: SubRec encodes yuv420p, encoder/ffvencoder.cpp:283)"
    mkdir -p "$BLD/x264"
    ( cd "$BLD/x264" && "$SRC/x264/configure" \
        --host="$HOST" --cross-prefix="$HOST-" --prefix="$DEPS" \
        --enable-static --enable-pic --disable-cli --disable-opencl \
        --bit-depth=8 --chroma-format=420 \
        --disable-avs --disable-swscale --disable-lavf --disable-ffms --disable-gpac --disable-lsmash \
      && make -j"$JOBS" && make install-lib-static )
fi

if [ "$VARIANT" = lgpl-openh264 ]; then
    log "OpenH264 (static)"
    # verify: OpenH264 Makefile variables for MinGW cross builds.
    make -C "$SRC/openh264" -j"$JOBS" OS=mingw_nt ARCH=x86_64 \
        CC="$HOST-gcc" CXX="$HOST-g++" AR="$HOST-ar" PREFIX="$DEPS" install-static
fi

# --- FFmpeg ----------------------------------------------------------------------------
# Components SubRec uses (file:line evidence in README.md, "Components").
encoders=(aac h264_nvenc h264_amf h264_qsv)
decoders=(rawvideo mjpeg h264 pcm_u8 pcm_s16le pcm_s32le pcm_f32le)
parsers=(h264 mjpeg)
muxers=(mp4)
demuxers=()
indevs=(dshow)
protocols=(file)
# buffer/buffersink/abuffer/abuffersink are always built into libavfilter (not configurable).
# scale/aresample/format/aformat are inserted automatically by AVFILTER_AUTO_CONVERT_ALL.
filters=(volume amix aresample aformat scale format anull null split fps)
# Screen capture backend "ddagrab" (capture/ddagrab_screen_source.cpp): DXGI Desktop Duplication
# as a libavfilter source. It outputs AV_PIX_FMT_D3D11 frames (sw_format bgra), which go to
# h264_nvenc/h264_amf directly via hw_frames_ctx, or through "hwdownload,format=bgra,scale,
# format=yuv420p" to system memory for every other encoder. hwupload/hwmap/scale_d3d11 are not
# used by SubRec today; they keep GPU-side conversion (e.g. scale_d3d11=format=nv12 for QSV)
# possible without another FFmpeg rebuild and cost a few KB.
# configure (n8.0.3): ddagrab_filter_deps="d3d11va IDXGIOutput1 DXGI_OUTDUPL_FRAME_INFO",
# scale_d3d11_filter_deps="d3d11va"; hwupload/hwdownload/hwmap have no deps.
filters+=(ddagrab hwdownload hwupload hwmap scale_d3d11)
extra=()

if [ "$WITH_TEST_COMPONENTS" = 1 ]; then
    # tests/input_startup and tests/muxer_lifecycle, and the "-f lavfi" smoke tests of ffmpeg.exe.
    # nut: muxer_lifecycle writes copied.nut and reads it back with avformat_open_input.
    # wrapped_avframe: the lavfi indev labels its video stream with this codec id, so any
    # consumer that opens a decoder for it (ffmpeg.exe, SubRec's ffvdecoder) needs the decoder.
    # (lavfi audio from "sine" is s16 -> pcm_s16le, already in the decoder list.)
    # mov: tools/pc2_verify.ps1 reads SubRec's .mp4 back with "ffmpeg.exe -i rec.mp4 -c copy -f null".
    indevs+=(lavfi); filters+=(sine color); demuxers+=(wav matroska nut mov)
    # audio_mix_aac: decode native AAC packets to check reconstructed peaks.
    decoders+=(wrapped_avframe aac)
    muxers+=(null nut); encoders+=(pcm_s16le rawvideo)
fi

case $VARIANT in
    gpl)
        encoders+=(libx264); extra+=(--enable-gpl --enable-libx264) ;;
    lgpl)
        # Software fallback via the Windows Media Foundation H.264 encoder. Needs a code change:
        # add "h264_mf" to the candidates in encoder/ffvencoder.cpp:301-306.
        encoders+=(h264_mf); extra+=(--enable-mediafoundation) ;;
    lgpl-openh264)
        encoders+=(h264_mf libopenh264); extra+=(--enable-mediafoundation --enable-libopenh264) ;;
esac

join() { local IFS=,; echo "$*"; }

args=(
    --prefix="$OUT"
    --enable-cross-compile --cross-prefix="$HOST-" --target-os=mingw32 --arch=x86_64
    --pkg-config=pkg-config --pkg-config-flags=--static
    --enable-shared --disable-static
    --disable-everything --disable-autodetect
    --disable-ffplay --disable-ffprobe --disable-doc --disable-network --disable-debug
    --enable-w32threads
    --enable-avdevice --enable-avfilter --enable-swscale --enable-swresample
    --enable-d3d11va --enable-dxva2
    --enable-ffnvcodec --enable-nvenc --enable-cuda
    --enable-amf
    --enable-libvpl
    --enable-encoder="$(join "${encoders[@]}")"
    --enable-decoder="$(join "${decoders[@]}")"
    --enable-parser="$(join "${parsers[@]}")"
    --enable-muxer="$(join "${muxers[@]}")"
    --enable-indev="$(join "${indevs[@]}")"
    --enable-protocol="$(join "${protocols[@]}")"
    --enable-filter="$(join "${filters[@]}")"
    "${extra[@]}"
    --extra-cflags="-I$DEPS/include"
    --extra-ldflags="-L$DEPS/lib -static"
    --extra-version="subrec-$VARIANT"
)
[ ${#demuxers[@]} -eq 0 ] || args+=(--enable-demuxer="$(join "${demuxers[@]}")")

log "FFmpeg configure ($VARIANT)"
rm -rf "$BLD/ffmpeg" "$OUT/bin" "$OUT/lib" "$OUT/include"
mkdir -p "$BLD/ffmpeg"
( cd "$BLD/ffmpeg" && "$FFSRC/configure" "${args[@]}" ) \
    || { tail -n 40 "$BLD/ffmpeg/ffbuild/config.log" >&2 || true; die "FFmpeg configure failed"; }

# configure silently drops components whose dependencies are missing: check every one.
upper() { tr '[:lower:]' '[:upper:]' <<<"$1"; }
need_cfg() { grep -q "^#define $1 1\$" "$2" || die "FFmpeg configure did not enable $1"; }
cc=$BLD/ffmpeg/config_components.h

# ddagrab self-check with a precise reason. Its type checks (configure: check_type
# "windows.h dxgi1_2.h" IDXGIOutput1 / DXGI_OUTDUPL_FRAME_INFO) are not written to config.h, so
# report them from config.log; they fail with too old mingw-w64 headers.
if ! grep -q '^#define CONFIG_DDAGRAB_FILTER 1$' "$cc"; then
    grep -q '^#define CONFIG_D3D11VA 1$' "$BLD/ffmpeg/config.h" \
        || log "ddagrab: d3d11va is disabled (needs dxva.h, ID3D11VideoDecoder, ID3D11VideoContext)"
    grep -n -A3 -E 'check_type .*(IDXGIOutput1|DXGI_OUTDUPL_FRAME_INFO)' "$BLD/ffmpeg/ffbuild/config.log" >&2 || true
    die "FFmpeg configure did not enable the ddagrab filter (deps: d3d11va IDXGIOutput1 DXGI_OUTDUPL_FRAME_INFO)"
fi
grep -q '^#define CONFIG_D3D11VA 1$' "$BLD/ffmpeg/config.h" || die "d3d11va hwcontext is disabled"
# IDXGIOutput5 is optional (ddagrab then uses DuplicateOutput1 for 10-bit/HDR desktops); log it.
if grep -q '^#define HAVE_IDXGIOUTPUT5 1$' "$BLD/ffmpeg/config.h"; then
    log "ddagrab: IDXGIOutput5 available (10-bit/HDR output formats)"
else
    log "ddagrab: IDXGIOutput5 missing, only 8-bit BGRA capture"
fi
for c in "${encoders[@]}";  do need_cfg "CONFIG_$(upper "$c")_ENCODER"  "$cc"; done
for c in "${decoders[@]}";  do need_cfg "CONFIG_$(upper "$c")_DECODER"  "$cc"; done
for c in "${parsers[@]}";   do need_cfg "CONFIG_$(upper "$c")_PARSER"   "$cc"; done
for c in "${muxers[@]}";    do need_cfg "CONFIG_$(upper "$c")_MUXER"    "$cc"; done
for c in "${demuxers[@]}";  do need_cfg "CONFIG_$(upper "$c")_DEMUXER"  "$cc"; done
for c in "${indevs[@]}";    do need_cfg "CONFIG_$(upper "$c")_INDEV"    "$cc"; done
for c in "${protocols[@]}"; do need_cfg "CONFIG_$(upper "$c")_PROTOCOL" "$cc"; done
for c in "${filters[@]}";   do need_cfg "CONFIG_$(upper "$c")_FILTER"   "$cc"; done

# Only the ffmpeg program is built. configure pulls in the filters fftools needs by itself
# (ffmpeg_select in configure of n8.0.3), even with --disable-everything.
mak=$BLD/ffmpeg/ffbuild/config.mak
grep -q '^CONFIG_FFMPEG=yes$' "$mak" || die "ffmpeg program is not enabled"
grep -q '^!CONFIG_FFPLAY=yes$' "$mak" || die "ffplay is enabled"
grep -q '^!CONFIG_FFPROBE=yes$' "$mak" || die "ffprobe is enabled"
for c in aformat anull atrim crop format hflip null rotate transpose trim vflip; do
    need_cfg "CONFIG_$(upper "$c")_FILTER" "$cc"
done

# License guard: the variant must produce exactly the intended license.
cfgh=$BLD/ffmpeg/config.h
grep -q '^#define CONFIG_NONFREE 0$' "$cfgh" || die "nonfree is enabled"
grep -q '^#define CONFIG_VERSION3 0$' "$cfgh" || die "version3 is enabled (not needed by any dependency)"
if [ "$VARIANT" = gpl ]; then
    grep -q '^#define CONFIG_GPL 1$' "$cfgh" || die "gpl variant without CONFIG_GPL"
else
    grep -q '^#define CONFIG_GPL 0$' "$cfgh" || die "LGPL variant has CONFIG_GPL enabled"
fi

log "FFmpeg build"
make -C "$BLD/ffmpeg" -j"$JOBS"
make -C "$BLD/ffmpeg" install

# `make install` puts the MSVC-style import libraries (<comp>.lib) into bin/, but
# cmake/SubRecFFmpeg.cmake, capture/media and the tests expect ${FFMPEG_ROOT}/lib/<comp>.lib.
# (The MinGW import libraries lib<comp>.dll.a are already in lib/.)
log "moving import libraries bin/*.lib -> lib/"
shopt -s nullglob
for f in "$OUT"/bin/*.lib; do mv -f "$f" "$OUT/lib/"; done
shopt -u nullglob
for comp in avutil avcodec avformat avfilter avdevice swscale swresample; do
    lib=$OUT/lib/$comp.lib
    [ -s "$lib" ] || die "missing import library $lib"
    [ "$(head -c 8 "$lib")" = '!<arch>' ] || die "$lib is not an archive/import library"
    [ -s "$OUT/lib/lib$comp.dll.a" ] || die "missing import library $OUT/lib/lib$comp.dll.a"
done
if compgen -G "$OUT/bin/*.lib" >/dev/null; then die "bin/ still contains .lib files"; fi

# --- checks on the result ----------------------------------------------------------------
cd "$OUT/bin"
actual=$(ls -1 ./*.dll | sed 's|^\./||' | sort | tr '\n' ' ')
expected=$(tr ' ' '\n' <<<"$EXPECTED_DLLS" | sed '/^$/d' | sort | tr '\n' ' ')
[ "$actual" = "$expected" ] || die "DLL set changed (soname bump?): got [$actual] expected [$expected]"
[ "$(ls -1 ./*.exe 2>/dev/null | sed 's|^\./||' | tr '\n' ' ')" = "ffmpeg.exe " ] \
    || die "bin/ must contain exactly ffmpeg.exe as program, got [$(ls -1 ./*.exe 2>/dev/null | tr '\n' ' ')]"

"$HOST-strip" --strip-unneeded ./*.dll ./ffmpeg.exe

# No MinGW runtime or third-party DLL may be needed at run time (all linked statically).
# ffmpeg.exe imports the SubRec FFmpeg DLLs (EXPECTED_DLLS) plus Windows system DLLs only.
system_dlls='^(kernel32|user32|gdi32|advapi32|ole32|oleaut32|shell32|shlwapi|psapi|bcrypt|msvcrt|ucrtbase|api-ms-win-[a-z0-9-]+|ws2_32|secur32|d3d9|d3d11|dxgi|dxva2|mfplat|mf|evr|cfgmgr32|setupapi|version|winmm)\.dll$'
for dll in ./*.dll ./ffmpeg.exe; do
    while read -r imp; do
        lower=$(tr '[:upper:]' '[:lower:]' <<<"$imp")
        case " $EXPECTED_DLLS " in *" $imp "*) continue ;; esac
        [[ $lower =~ $system_dlls ]] || die "$dll imports $imp (not a Windows system DLL)"
    done < <("$HOST-objdump" -p "$dll" | sed -n 's/^[[:space:]]*DLL Name: //p')
done

# --- record what was built -----------------------------------------------------------------
sanitize() { sed -e "s|$WORK|<WORK>|g" -e "s|${HOME:-/nonexistent-home}|<HOME>|g"; }
{
    echo "variant=$VARIANT"
    echo "test_components=$WITH_TEST_COMPONENTS"
    echo "host=$(uname -srm)"
    if [ -r /etc/os-release ]; then (. /etc/os-release; echo "os=${PRETTY_NAME:-unknown}"); fi
    echo "cc=$("$HOST-gcc" --version | head -n1)"
    echo "cxx=$("$HOST-g++" --version | head -n1)"
    echo "nasm=$(nasm -v)"
    echo "cmake=$(cmake --version | head -n1)"
    if command -v dpkg-query >/dev/null; then
        echo "mingw-w64-headers=$(dpkg-query -W -f='${Version}' mingw-w64-x86-64-dev 2>/dev/null || echo unknown)"
    fi
} | sanitize > "$INFO/toolchain.txt"
printf '%s\n' "${args[@]}" | sanitize > "$INFO/configure-args.txt"
sha256sum ./*.dll ./ffmpeg.exe > "$INFO/binaries.sha256"

mkdir -p "$INFO/licenses"
for name in $(cut -f1 "$INFO/sources.tsv"); do
    for f in "$SRC/$name"/COPYING* "$SRC/$name"/LICENSE*; do
        if [ -f "$f" ]; then cp "$f" "$INFO/licenses/$name-$(basename "$f")"; fi
    done
done

log "done: $OUT"
cat "$INFO/binaries.sha256" >&2
