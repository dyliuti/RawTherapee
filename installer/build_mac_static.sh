#!/usr/bin/env bash
# Build macOS RawEngine as output_mac_static/<arch>/libtherapee.a.
# PhotoEditor supplies the shared codec dependencies listed in EXCLUDED_DEPS.
#
# Prerequisite: run build_mac_deps.sh first (static dep prefix).
#
# Usage:
#   bash build_mac_static.sh [--arch arm64|x86_64] [--clean]
#   MAC_DEPS_ROOT=/path/to/output_mac_deps RAWENGINE_INSTALL_DIR=/dst bash build_mac_static.sh
#   PHOTOEDITOR_RAWTHERAPEE_MAC_DIR=/path/to/extra/rawtherapee/mac bash build_mac_static.sh
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
RT_DIR="$(dirname "$SCRIPT_DIR")"
OUTPUT_DIR="$SCRIPT_DIR/output_mac_static"
ARCH="${MAC_ARCH:-arm64}"
DEPLOYMENT_TARGET="${MACOSX_DEPLOYMENT_TARGET:-12.0}"
JOBS="${JOBS:-$(sysctl -n hw.logicalcpu 2>/dev/null || echo 4)}"
RAWENGINE_INSTALL_DIR="${RAWENGINE_INSTALL_DIR:-}"
DO_CLEAN=0

while [[ $# -gt 0 ]]; do
    case "$1" in
        --clean) DO_CLEAN=1; shift ;;
        --arch) ARCH="$2"; shift 2 ;;
        *) echo "[ERROR] Unknown option: $1"; exit 1 ;;
    esac
done
case "$ARCH" in
    arm64|x86_64) ;;
    *) echo "[ERROR] Unsupported arch: $ARCH (use arm64 or x86_64)"; exit 1 ;;
esac
BUILD_DIR="$RT_DIR/build_mac_static_$ARCH"
DEPS_PREFIX="${MAC_DEPS_ROOT:-$SCRIPT_DIR/output_mac_deps}/macos-$ARCH"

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
# RAWENGINE_ONLY removes svgrender.cc, so the raw engine needs no SVG backend
# (and no librsvg/lunasvg FetchContent). Keep the default SVG_BACKEND=librsvg;
# Dependencies.cmake skips SVG entirely under RAWENGINE_ONLY.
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
    -DRAWENGINE_ONLY=ON \
    -DRAWENGINE_STATIC=ON \
    -DWITH_JXL=OFF \
    -DWITH_SYSTEM_LIBRAW=OFF \
    "${OMP_ARGS[@]}"
cmake --build "$BUILD_DIR" -j"$JOBS" --target rawengine

BUILT_ARCHIVE="$BUILD_DIR/rtengine/libRawEngine.a"
ENGINE_ARCHIVE="$BUILD_DIR/rtengine/librtengine.a"
LIBRAW_ARCHIVE="$BUILD_DIR/external/libraw/lib/.libs/libraw_r.a"
FMT_ARCHIVE="$BUILD_DIR/_deps/fmt-build/libfmt.a"
for a in "$BUILT_ARCHIVE" "$ENGINE_ARCHIVE" "$BUILD_DIR/external/libcjson.a" "$BUILD_DIR/external/libjpeg_ijg.a" "$BUILD_DIR/external/libklt.a" "$LIBRAW_ARCHIVE" "$FMT_ARCHIVE"; do
    [[ -f "$a" ]] || { echo "[ERROR] expected static archive missing: $a"; exit 1; }
done

# A static library does not absorb its static deps. Merge wrapper + rtengine +
# vendored LibRaw + fmt + every dep-prefix *.a into one consumer-facing archive.
# 与 PhotoEditor 的 ImgDecodec vendored 静态栈去重（同 Windows 静态版）：这六个库
# ImgDecodec 自己也带（版本略不同），并入 libtherapee.a 会在 app 链接时与 ImgDecodec
# 同名符号重复；改为由 ImgDecodec 的链接行提供，最终可执行文件里每个符号只出现一份。
EXCLUDED_DEPS="libexiv2.a liblcms2.a libjpeg.a libtiff.a libexpat.a libz.a"
# Darwin runs initializers in archive member order. Initialize GLib's quark
# table and GObject before glibmm/giomm or RT's C++ global constructors.
INIT_LIBS=("$DEPS_PREFIX/lib/libglib-2.0.a" "$DEPS_PREFIX/lib/libgobject-2.0.a")
DEP_LIBS=()
for dep in "$DEPS_PREFIX"/lib/*.a; do
    [[ -f "$dep" ]] || continue
    base="$(basename "$dep")"
    [[ "$base" == libglib-2.0.a || "$base" == libgobject-2.0.a ]] && continue
    # RawTherapee uses the regular JPEG API; TurboJPEG duplicates jpeg_* cores.
    [[ "$base" == "libturbojpeg.a" ]] && continue
    # Use the fmt built into the CMake tree, never a second prefix copy.
    [[ "$base" == "libfmt.a" ]] && continue
    case " $EXCLUDED_DEPS " in
        *" $base "*) echo "[merge] skip (provided by ImgDecodec): $base"; continue ;;
    esac
    DEP_LIBS+=("$dep")
done

ARCHIVE="$OUTPUT_DIR/$ARCH/libtherapee.a"
mkdir -p "$OUTPUT_DIR/$ARCH"
libtool -static -o "$ARCHIVE" \
    "${INIT_LIBS[@]}" "$BUILT_ARCHIVE" "$ENGINE_ARCHIVE" "$BUILD_DIR/external/libcjson.a" "$BUILD_DIR/external/libjpeg_ijg.a" "$BUILD_DIR/external/libklt.a" "$LIBRAW_ARCHIVE" "$FMT_ARCHIVE" "${DEP_LIBS[@]}"

# Headers (match build_ios.sh layout so rawtherapee.cmake include dir works).
cp "$RT_DIR/rtengine/raw_engine.h" "$OUTPUT_DIR/include/"
cp "$RT_DIR/rtengine/rawengine_types.h" "$OUTPUT_DIR/include/"
cp "$RT_DIR/rtengine/raw_engine_error_def.h" "$OUTPUT_DIR/include/"
mkdir -p "$OUTPUT_DIR/include/libraw"
cp "$RT_DIR/external/libraw/libraw"/*.h "$OUTPUT_DIR/include/libraw/"

# Link and run a consumer to catch missing symbols and startup failures. GLib +
# cairo-quartz pull these system libs/frameworks; keep in sync with the
# INTERFACE_LINK_LIBRARIES list in PhotoEditor's rawtherapee.cmake Darwin branch.
# 六个 ImgDecodec 拥有的库(exiv2/lcms2/jpeg/tiff/expat/zlib)有意不进 libtherapee.a，
# 单靠本归档无法解析它们的符号——通过 RAWENGINE_EXTERNAL_LIBS 传入这些库即可跑自检，
# 否则跳过；真正的完整链接验证在 PhotoEditor 的 app 构建里（那里会链 ImgDecodec）。
if [[ -n "${RAWENGINE_EXTERNAL_LIBS:-}" ]]; then
    LINKCHECK_SRC="$BUILD_DIR/rawengine_linkcheck.cpp"
    printf '%s\n' '#include "raw_engine.h"' \
        'int main() { return rte_api_version() > 0 ? 0 : 1; }' > "$LINKCHECK_SRC"
    xcrun --sdk macosx clang++ -arch "$ARCH" -isysroot "$SYSROOT" \
        "-mmacosx-version-min=$DEPLOYMENT_TARGET" \
        -I"$OUTPUT_DIR/include" "$LINKCHECK_SRC" "$ARCHIVE" \
        $RAWENGINE_EXTERNAL_LIBS \
        -lc++ -lm -liconv -lresolv \
        -framework Foundation -framework CoreFoundation -framework CoreServices \
        -framework ApplicationServices -framework CoreGraphics -framework AppKit \
        -o "$BUILD_DIR/rawengine_linkcheck"
    "$BUILD_DIR/rawengine_linkcheck"
    echo "[verify] consumer link and startup passed (with external libs)"
else
    echo "[verify] skipped standalone linkcheck (exiv2/lcms2/jpeg/tiff/expat/zlib come from ImgDecodec)"
fi

# Runtime resources (color/camera tables), same set as build_ios.sh.
RTDATA_DIR="$RT_DIR/rtdata"
for dir in dcpprofiles external iccprofiles profiles; do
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

# Refresh only the selected PhotoEditor prebuilt, preserving the shared SDK headers.
if [[ -n "${PHOTOEDITOR_RAWTHERAPEE_MAC_DIR:-}" ]]; then
    slice="$ARCH"
    [[ "$slice" == x86_64 ]] && slice=intel
    dest="$PHOTOEDITOR_RAWTHERAPEE_MAC_DIR/$slice"
    [[ -d "$dest" ]] || { echo "[ERROR] missing PhotoEditor slice: $dest"; exit 1; }
    xcrun lipo "$ARCHIVE" -verify_arch "$ARCH"
    cmake -E copy_if_different "$ARCHIVE" "$dest/libtherapee.a"
    echo "Installed PhotoEditor archive: $dest/libtherapee.a"
fi

echo ""
echo "Single merged static RawEngine archive created:"
echo "  $ARCHIVE"
echo "Headers:   $OUTPUT_DIR/include"
echo "Resources: $OUTPUT_DIR/resource"
