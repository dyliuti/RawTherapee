#!/usr/bin/env bash
# Build RawEngine for native macOS arm64 as a SINGLE self-contained SHARED
# library (installer/output_mac_dylib/arm64/libtherapee.dylib) that statically
# absorbs rtengine + vendored LibRaw + fmt + every third-party static dep from
# output_mac_deps (glib/cairo/exiv2/lensfun/...). Result: ONE dylib, no scattered
# dependency dylibs, and GLib lives as a single instance inside this one image
# (loaded once → initialised once), unlike a static .a dragged into libutil.dylib.
#
# Prerequisite: run build_mac_deps.sh first (static dep prefix).
#   bash build_mac_dylib.sh [--clean]
#   MAC_DEPS_ROOT=/path RAWENGINE_INSTALL_DIR=/dst bash build_mac_dylib.sh
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
RT_DIR="$(dirname "$SCRIPT_DIR")"
BUILD_DIR="$RT_DIR/build_mac_dylib"
OUTPUT_DIR="$SCRIPT_DIR/output_mac_dylib"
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

for tool in cmake ninja xcrun; do
    command -v "$tool" >/dev/null 2>&1 || { echo "[ERROR] missing tool: $tool"; exit 1; }
done
[[ -d "$DEPS_PREFIX/lib" ]] || { echo "[ERROR] run build_mac_deps.sh first: $DEPS_PREFIX"; exit 1; }

[[ $DO_CLEAN -eq 1 ]] && rm -rf "$BUILD_DIR" "$OUTPUT_DIR"
mkdir -p "$BUILD_DIR" "$OUTPUT_DIR/include" "$OUTPUT_DIR/resource" "$OUTPUT_DIR/$ARCH"
SYSROOT="$(xcrun --sdk macosx --show-sdk-path)"

LUNASVG_ARGS=()
LUNASVG_SRC="${LUNASVG_SRC:-$RT_DIR/build_ios/ios-arm64/_deps/lunasvg-src}"
[[ -d "$LUNASVG_SRC" ]] && LUNASVG_ARGS=(-DFETCHCONTENT_SOURCE_DIR_LUNASVG="$LUNASVG_SRC")

# glib/cairo/exiv2 的静态依赖需要这些系统库/框架；把它们显式加到 SHARED 链接，确保 therapee.dylib
# 自包含、运行时除系统库外零外部依赖。-L 指向静态前缀，解析 glib pkg-config 带出的裸 -lintl（macOS
# 无系统 libintl，须从前缀的 libintl.a 解析）。
SELF_LINK_FLAGS="-L$DEPS_PREFIX/lib -liconv -lresolv -framework Foundation -framework CoreFoundation -framework CoreServices -framework ApplicationServices -framework CoreGraphics -framework AppKit"
# APPEND_MARKER_1

echo "[cmake] Configuring native macOS $ARCH self-contained SHARED engine"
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
    -DCMAKE_FIND_LIBRARY_SUFFIXES=.a \
    -DFETCHCONTENT_SOURCE_DIR_FMT="$DEPS_PREFIX/share/rawengine/fmt-src" \
    "${LUNASVG_ARGS[@]}" \
    -DRAWENGINE_ONLY=ON \
    -DRAWENGINE_STATIC=OFF \
    -DWITH_JXL=OFF \
    -DSVG_BACKEND=lunasvg \
    -DWITH_SYSTEM_LIBRAW=OFF \
    -DOPTION_OMP=OFF \
    -DCMAKE_SHARED_LINKER_FLAGS="$SELF_LINK_FLAGS"
cmake --build "$BUILD_DIR" -j"$JOBS" --target rawengine

DYLIB="$BUILD_DIR/rtengine/libtherapee.dylib"
[[ -f "$DYLIB" ]] || { echo "[ERROR] expected $DYLIB not produced"; exit 1; }

# 自包含校验：除系统库(/usr/lib,/System)外不得再引用任何外部 dylib（glib/cairo/exiv2/... 必须已内联）。
echo "[verify] external non-system dylib deps (must be empty):"
LEAKED="$(otool -L "$DYLIB" | tail -n +2 | awk '{print $1}' \
    | grep -vE '^/usr/lib/|^/System/|@rpath/libtherapee' || true)"
if [[ -n "$LEAKED" ]]; then
    echo "$LEAKED"
    echo "[ERROR] dylib is NOT self-contained; above deps leaked"
    exit 1
fi
echo "  (none — fully self-contained)"
install_name_tool -id "@rpath/libtherapee.dylib" "$DYLIB"
# APPEND_MARKER_2

cp "$RT_DIR/rtengine/raw_engine.h" "$OUTPUT_DIR/include/"
cp "$RT_DIR/rtengine/rawengine_types.h" "$OUTPUT_DIR/include/"
cp "$RT_DIR/rtengine/raw_engine_error_def.h" "$OUTPUT_DIR/include/"
mkdir -p "$OUTPUT_DIR/include/libraw"
cp "$RT_DIR/external/libraw/libraw"/*.h "$OUTPUT_DIR/include/libraw/"

# RUN (not just link) a consumer: loading the dylib fires GLib's constructor
# (glib_init). The static-.a-in-libutil build aborted here; this proves the
# single-image dylib initialises GLib cleanly.
RUNCHK="$BUILD_DIR/rawengine_runcheck"
printf '%s\n' '#include "raw_engine.h"' \
    '#include <cstdio>' \
    'int main(){ int v = rte_api_version(); std::printf("rte_api_version=%d\n", v); return v > 0 ? 0 : 2; }' \
    > "$BUILD_DIR/rawengine_runcheck.cpp"
xcrun --sdk macosx clang++ -arch "$ARCH" -isysroot "$SYSROOT" \
    "-mmacosx-version-min=$DEPLOYMENT_TARGET" -I"$OUTPUT_DIR/include" \
    "$BUILD_DIR/rawengine_runcheck.cpp" "$DYLIB" \
    -Wl,-rpath,"$BUILD_DIR/rtengine" -lc++ -o "$RUNCHK"
echo "[verify] running consumer to exercise GLib init..."
if "$RUNCHK"; then
    echo "[verify] run OK — GLib initialised cleanly inside the single dylib"
else
    echo "[ERROR] consumer crashed/failed at load (GLib init); self-contained dylib unusable"
    exit 1
fi

# Resources (color/camera tables).
RTDATA_DIR="$RT_DIR/rtdata"
for d in dcpprofiles external iccprofiles profiles; do
    [[ -d "$RTDATA_DIR/$d" ]] && cp -R "$RTDATA_DIR/$d" "$OUTPUT_DIR/resource/"
done
for f in cammatrices.json dcraw.json rt.json; do
    [[ -f "$RTDATA_DIR/$f" ]] && cp "$RTDATA_DIR/$f" "$OUTPUT_DIR/resource/"
done
[[ -f "$BUILD_DIR/rtengine/camconst.json" ]] && cp "$BUILD_DIR/rtengine/camconst.json" "$OUTPUT_DIR/resource/"
[[ -d "$RTDATA_DIR/languages" ]] && cp -R "$RTDATA_DIR/languages" "$OUTPUT_DIR/resource/"

cp "$DYLIB" "$OUTPUT_DIR/$ARCH/libtherapee.dylib"
codesign --force --sign - "$OUTPUT_DIR/$ARCH/libtherapee.dylib" 2>/dev/null || true

if [[ -n "$RAWENGINE_INSTALL_DIR" ]]; then
    mkdir -p "$RAWENGINE_INSTALL_DIR/$ARCH" "$RAWENGINE_INSTALL_DIR/include"
    cp "$OUTPUT_DIR/$ARCH/libtherapee.dylib" "$RAWENGINE_INSTALL_DIR/$ARCH/"
    cp "$OUTPUT_DIR/include/"*.h "$RAWENGINE_INSTALL_DIR/include/"
    echo "Installed self-contained libtherapee.dylib to: $RAWENGINE_INSTALL_DIR/$ARCH"
fi

echo ""
echo "Self-contained SHARED RawEngine created:"
echo "  $OUTPUT_DIR/$ARCH/libtherapee.dylib"
echo "Headers:   $OUTPUT_DIR/include"
echo "Resources: $OUTPUT_DIR/resource"
