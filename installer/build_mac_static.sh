#!/usr/bin/env bash
# Build RawEngine for native macOS arm64 as a SINGLE merged static library
# (installer/output_mac_static/arm64/libtherapee.a) that pulls in rtengine,
# vendored LibRaw, fmt, and every third-party static dep from output_mac_deps.
#
# Goal: desktop distribution with no scattered .dylib — the consumer links one
# archive and only needs the system C++/math libs and a few Apple frameworks.
# This mirrors build_ios.sh's libtool merge, but targets the macOS SDK.
#
# Prerequisite: run build_mac_deps.sh first (static dep prefix).
#
# Usage:
#   bash build_mac_static.sh [--clean]
#   MAC_DEPS_ROOT=/path/to/output_mac_deps RAWENGINE_INSTALL_DIR=/dst bash build_mac_static.sh
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
RT_DIR="$(dirname "$SCRIPT_DIR")"
BUILD_DIR="$RT_DIR/build_mac_static"
OUTPUT_DIR="$SCRIPT_DIR/output_mac_static"
ARCH="arm64"
DEPLOYMENT_TARGET="${MACOSX_DEPLOYMENT_TARGET:-12.0}"
JOBS="${JOBS:-$(sysctl -n hw.logicalcpu 2>/dev/null || echo 4)}"
DEPS_PREFIX="${MAC_DEPS_ROOT:-$SCRIPT_DIR/output_mac_deps}/macos-arm64"
RAWENGINE_INSTALL_DIR="${RAWENGINE_INSTALL_DIR:-}"
DO_CLEAN=0

while [[ $# -gt 0 ]]; do
    case "$1" in
        --clean) DO_CLEAN=1; shift ;;
        *) echo "[ERROR] Unknown option: $1"; exit 1 ;;
    esac
done

for tool in cmake ninja libtool xcrun; do
    command -v "$tool" >/dev/null 2>&1 || { echo "[ERROR] missing tool: $tool"; exit 1; }
done
if [[ ! -d "$DEPS_PREFIX/lib" ]]; then
    echo "[ERROR] static dep prefix not found: $DEPS_PREFIX"
    echo "        Run installer/build_mac_deps.sh first."
    exit 1
fi

[[ $DO_CLEAN -eq 1 ]] && rm -rf "$BUILD_DIR" "$OUTPUT_DIR"
mkdir -p "$BUILD_DIR" "$OUTPUT_DIR/include" "$OUTPUT_DIR/resource"
SYSROOT="$(xcrun --sdk macosx --show-sdk-path)"
# APPEND_MARKER_1

# OpenMP: keep the merged archive fully self-contained by default (no libomp
# companion dylib). Opt in by providing a STATIC libomp.a + omp.h in the dep
# prefix; it then gets merged into libtherapee.a like any other static dep.
OMP_ARGS=(-DOPTION_OMP=OFF)
if [[ -f "$DEPS_PREFIX/lib/libomp.a" && -f "$DEPS_PREFIX/include/omp.h" ]]; then
    echo "[cmake] OpenMP enabled (static libomp.a found in dep prefix)"
    OMP_ARGS=(
        -DOPTION_OMP=ON
        "-DOpenMP_C_FLAGS=-Xclang -fopenmp -I$DEPS_PREFIX/include"
        -DOpenMP_C_LIB_NAMES=omp
        "-DOpenMP_CXX_FLAGS=-Xclang -fopenmp -I$DEPS_PREFIX/include"
        -DOpenMP_CXX_LIB_NAMES=omp
        "-DOpenMP_omp_LIBRARY=$DEPS_PREFIX/lib/libomp.a"
    )
fi

echo "[cmake] Configuring native macOS $ARCH static engine"
# lunasvg 用 FetchContent 从 github 拉源码；离线/网络不稳时复用已预取的源码树（优先 iOS 构建里的），
# 避免 git clone 失败。可用 LUNASVG_SRC 覆盖。
LUNASVG_ARGS=()
LUNASVG_SRC="${LUNASVG_SRC:-$RT_DIR/build_ios/ios-arm64/_deps/lunasvg-src}"
if [[ -d "$LUNASVG_SRC" ]]; then
    echo "[cmake] Using prefetched lunasvg: $LUNASVG_SRC"
    LUNASVG_ARGS=(-DFETCHCONTENT_SOURCE_DIR_LUNASVG="$LUNASVG_SRC")
fi
PKG_CONFIG_PATH= \
PKG_CONFIG_LIBDIR="$DEPS_PREFIX/lib/pkgconfig:$DEPS_PREFIX/share/pkgconfig" \
cmake -S "$RT_DIR" -B "$BUILD_DIR" -G Ninja \
    -DCMAKE_OSX_ARCHITECTURES="$ARCH" \
    -DCMAKE_OSX_DEPLOYMENT_TARGET="$DEPLOYMENT_TARGET" \
    -DCMAKE_OSX_SYSROOT="$SYSROOT" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_PREFIX_PATH="$DEPS_PREFIX" \
    -DCMAKE_FIND_ROOT_PATH="$DEPS_PREFIX" \
    -DCMAKE_FIND_ROOT_PATH_MODE_LIBRARY=ONLY \
    -DCMAKE_FIND_ROOT_PATH_MODE_INCLUDE=ONLY \
    -DCMAKE_FIND_ROOT_PATH_MODE_PACKAGE=ONLY \
    -DCMAKE_FIND_ROOT_PATH_MODE_PROGRAM=NEVER \
    -DFETCHCONTENT_SOURCE_DIR_FMT="$DEPS_PREFIX/share/rawengine/fmt-src" \
    "${LUNASVG_ARGS[@]}" \
    -DRAWENGINE_ONLY=ON \
    -DRAWENGINE_STATIC=ON \
    -DWITH_JXL=OFF \
    -DSVG_BACKEND=lunasvg \
    -DWITH_SYSTEM_LIBRAW=OFF \
    "${OMP_ARGS[@]}"
cmake --build "$BUILD_DIR" -j"$JOBS" --target rawengine
# APPEND_MARKER_2

BUILT_ARCHIVE="$BUILD_DIR/rtengine/libRawEngine.a"
ENGINE_ARCHIVE="$BUILD_DIR/rtengine/librtengine.a"
LIBRAW_ARCHIVE="$BUILD_DIR/rtengine/libraw/lib/.libs/libraw_r.a"
FMT_ARCHIVE="$BUILD_DIR/_deps/fmt-build/libfmt.a"
for a in "$BUILT_ARCHIVE" "$ENGINE_ARCHIVE" "$LIBRAW_ARCHIVE" "$FMT_ARCHIVE"; do
    [[ -f "$a" ]] || { echo "[ERROR] expected static archive missing: $a"; exit 1; }
done

# A static library does not absorb its static deps. Merge wrapper + rtengine +
# vendored LibRaw + fmt + every dep-prefix *.a into one consumer-facing archive.
DEP_LIBS=()
for dep in "$DEPS_PREFIX"/lib/*.a; do
    [[ -f "$dep" ]] || continue
    base="$(basename "$dep")"
    # RawTherapee uses the regular JPEG API; TurboJPEG duplicates jpeg_* cores.
    [[ "$base" == "libturbojpeg.a" ]] && continue
    # Use the fmt built into the CMake tree, never a second prefix copy.
    [[ "$base" == "libfmt.a" ]] && continue
    DEP_LIBS+=("$dep")
done

ARCHIVE="$OUTPUT_DIR/$ARCH/libtherapee.a"
mkdir -p "$OUTPUT_DIR/$ARCH"
libtool -static -o "$ARCHIVE" \
    "$BUILT_ARCHIVE" "$ENGINE_ARCHIVE" "$LIBRAW_ARCHIVE" "$FMT_ARCHIVE" "${DEP_LIBS[@]}"

# Headers (match build_ios.sh layout so rawtherapee.cmake include dir works).
cp "$RT_DIR/rtengine/raw_engine.h" "$OUTPUT_DIR/include/"
cp "$RT_DIR/rtengine/rawengine_types.h" "$OUTPUT_DIR/include/"
cp "$RT_DIR/rtengine/raw_engine_error_def.h" "$OUTPUT_DIR/include/"
mkdir -p "$OUTPUT_DIR/include/libraw"
cp "$RT_DIR/rtengine/libraw/libraw"/*.h "$OUTPUT_DIR/include/libraw/"

# Link (don't run) a consumer to catch missing transitive symbols. GLib +
# cairo-quartz + exiv2 pull these system libs/frameworks; keep in sync with the
# INTERFACE_LINK_LIBRARIES list in PhotoEditor's rawtherapee.cmake Darwin branch.
LINKCHECK_SRC="$BUILD_DIR/rawengine_linkcheck.cpp"
printf '%s\n' '#include "raw_engine.h"' \
    'int main() { return rte_api_version() > 0 ? 0 : 1; }' > "$LINKCHECK_SRC"
xcrun --sdk macosx clang++ -arch "$ARCH" -isysroot "$SYSROOT" \
    "-mmacosx-version-min=$DEPLOYMENT_TARGET" \
    -I"$OUTPUT_DIR/include" "$LINKCHECK_SRC" "$ARCHIVE" \
    -lc++ -lm -liconv -lz -lresolv \
    -framework Foundation -framework CoreFoundation -framework CoreServices \
    -framework ApplicationServices -framework CoreGraphics -framework AppKit \
    -o "$BUILD_DIR/rawengine_linkcheck"
echo "[verify] consumer link passed"
# APPEND_MARKER_3

# Runtime resources (color/camera tables), same set as build_ios.sh.
RTDATA_DIR="$RT_DIR/rtdata"
for dir in dcpprofiles iccprofiles profiles; do
    [[ -d "$RTDATA_DIR/$dir" ]] && cp -R "$RTDATA_DIR/$dir" "$OUTPUT_DIR/resource/"
done
for file in cammatrices.json dcraw.json rt.json; do
    [[ -f "$RTDATA_DIR/$file" ]] && cp "$RTDATA_DIR/$file" "$OUTPUT_DIR/resource/"
done
[[ -f "$BUILD_DIR/rtengine/camconst.json" ]] && cp "$BUILD_DIR/rtengine/camconst.json" "$OUTPUT_DIR/resource/"
[[ -d "$RTDATA_DIR/languages" ]] && cp -R "$RTDATA_DIR/languages" "$OUTPUT_DIR/resource/"

if [[ -n "$RAWENGINE_INSTALL_DIR" ]]; then
    mkdir -p "$RAWENGINE_INSTALL_DIR/$ARCH" "$RAWENGINE_INSTALL_DIR/include"
    cp "$ARCHIVE" "$RAWENGINE_INSTALL_DIR/$ARCH/"
    cp "$OUTPUT_DIR/include/"*.h "$RAWENGINE_INSTALL_DIR/include/"
    echo "Installed merged static engine to: $RAWENGINE_INSTALL_DIR"
fi

echo ""
echo "Single merged static RawEngine archive created:"
echo "  $ARCHIVE"
echo "Headers:   $OUTPUT_DIR/include"
echo "Resources: $OUTPUT_DIR/resource"
