#!/usr/bin/env bash
# Build RawEngine as a static iOS XCFramework.
#
# Third-party dependencies must already be cross-compiled for iOS. By default
# they are read from installer/output_ios_deps/<slice>, as produced by
# build_ios_deps.sh. This script never links macOS Homebrew libraries.
#
# Usage:
#   bash build_ios.sh
#   IOS_DEPS_ROOT=/path/to/ios/deps bash build_ios.sh --clean
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
RT_DIR="$(dirname "$SCRIPT_DIR")"
BUILD_ROOT="$RT_DIR/build_ios"
OUTPUT_DIR="$SCRIPT_DIR/output_ios"
XCFRAMEWORK_DIR="$OUTPUT_DIR/RawEngine.xcframework"
JOBS="${JOBS:-$(sysctl -n hw.logicalcpu 2>/dev/null || echo 4)}"
IOS_DEPS_ROOT="${IOS_DEPS_ROOT:-$SCRIPT_DIR/output_ios_deps}"
IOS_DEPLOYMENT_TARGET="${IOS_DEPLOYMENT_TARGET:-13.0}"
RAWENGINE_INSTALL_DIR="${RAWENGINE_INSTALL_DIR:-}"
DO_CLEAN=0

while [[ $# -gt 0 ]]; do
    case "$1" in
        --clean) DO_CLEAN=1; shift ;;
        *) echo "[ERROR] Unknown option: $1"; exit 1 ;;
    esac
done

# 仅构建真机 slice (ios-arm64)，不构建 iOS 模拟器。
if [[ ! -d "$IOS_DEPS_ROOT/ios-arm64" ]]; then
    echo "[ERROR] iOS dependency slices were not found below:"
    echo "        $IOS_DEPS_ROOT"
    echo "        Run installer/build_ios_deps.sh first."
    exit 1
fi

CMAKE_BIN="${CMAKE_BIN:-$(command -v cmake || true)}"
NINJA_BIN="${NINJA_BIN:-$(command -v ninja || true)}"
if [[ -z "$CMAKE_BIN" || ! -x "$CMAKE_BIN" ]]; then
    echo "[ERROR] cmake is required."
    exit 1
fi
if [[ -z "$NINJA_BIN" || ! -x "$NINJA_BIN" ]]; then
    echo "[ERROR] ninja is required."
    exit 1
fi
if ! command -v xcodebuild >/dev/null 2>&1; then
    echo "[ERROR] xcodebuild is required to create the XCFramework."
    exit 1
fi

if [[ "$DO_CLEAN" -eq 1 ]]; then
    rm -rf "$BUILD_ROOT" "$OUTPUT_DIR"
fi

mkdir -p "$BUILD_ROOT" "$OUTPUT_DIR/include" "$OUTPUT_DIR/resource"
cp "$RT_DIR/rtengine/raw_engine.h" "$OUTPUT_DIR/include/"
cp "$RT_DIR/rtengine/rawengine_types.h" "$OUTPUT_DIR/include/"
cp "$RT_DIR/rtengine/raw_engine_error_def.h" "$OUTPUT_DIR/include/"
mkdir -p "$OUTPUT_DIR/include/libraw"
cp "$RT_DIR/external/libraw/libraw"/*.h "$OUTPUT_DIR/include/libraw/"

build_slice() {
    local sdk="$1"
    local arch="$2"
    local slice="$3"
    local build_dir="$BUILD_ROOT/$slice"
    local deps_prefix="$IOS_DEPS_ROOT/$slice"
    local sdk_path
    # cmake 侧的 rawengine 静态库目标名是 RawEngine（rtengine/CMakeLists.txt
    # OUTPUT_NAME），合并后的产物直接落成 libtherapee.a，与 PhotoEditor 侧
    # rawtherapee.cmake 期望的文件名一致，不再需要事后手动改名。
    local built_archive="$build_dir/rtengine/libRawEngine.a"
    local archive="$build_dir/rtengine/libtherapee.a"
    sdk_path="$(xcrun --sdk "$sdk" --show-sdk-path)"

    # OpenMP：iOS 默认无 libomp。若 deps 里提供了 iOS 版 libomp.a + omp.h（由
    # build_ios_libomp.sh 装入 $deps_prefix），则放开 OpenMP（demosaic 多核加速）；
    # 否则回退到单线程（OPTION_OMP=OFF），保证脚本不因缺依赖而失败。
    local omp_args=()
    if [[ -f "$deps_prefix/lib/libomp.a" && -f "$deps_prefix/include/omp.h" ]]; then
        echo "[cmake] OpenMP enabled for $slice (libomp.a found)"
        omp_args=(
            -DOPTION_OMP=ON
            "-DOpenMP_C_FLAGS=-Xclang -fopenmp -I$deps_prefix/include"
            -DOpenMP_C_LIB_NAMES=omp
            "-DOpenMP_CXX_FLAGS=-Xclang -fopenmp -I$deps_prefix/include"
            -DOpenMP_CXX_LIB_NAMES=omp
            "-DOpenMP_omp_LIBRARY=$deps_prefix/lib/libomp.a"
        )
    else
        echo "[cmake] OpenMP disabled for $slice (no libomp.a in $deps_prefix; run build_ios_libomp.sh to enable)"
        omp_args=(-DOPTION_OMP=OFF)
    fi

    echo "[cmake] Building $slice ($sdk/$arch)"
    PKG_CONFIG_PATH= \
    PKG_CONFIG_LIBDIR="$deps_prefix/lib/pkgconfig:$deps_prefix/share/pkgconfig" \
    "$CMAKE_BIN" -S "$RT_DIR" -B "$build_dir" -G Ninja \
        -DCMAKE_SYSTEM_NAME=iOS \
        -DCMAKE_OSX_SYSROOT="$sdk_path" \
        -DCMAKE_OSX_ARCHITECTURES="$arch" \
        -DCMAKE_OSX_DEPLOYMENT_TARGET="$IOS_DEPLOYMENT_TARGET" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_PREFIX_PATH="$deps_prefix" \
        -DCMAKE_FIND_ROOT_PATH="$deps_prefix" \
        -DCMAKE_FIND_ROOT_PATH_MODE_PACKAGE=ONLY \
        -DCMAKE_FIND_ROOT_PATH_MODE_LIBRARY=ONLY \
        -DCMAKE_FIND_ROOT_PATH_MODE_INCLUDE=ONLY \
        -DCMAKE_FIND_ROOT_PATH_MODE_PROGRAM=NEVER \
        -DCMAKE_MAKE_PROGRAM="$NINJA_BIN" \
        -DFETCHCONTENT_SOURCE_DIR_FMT="$deps_prefix/share/rawengine/fmt-src" \
        -DRAWENGINE_ONLY=ON \
        -DRAWENGINE_STATIC=ON \
        "${omp_args[@]}" \
        -DWITH_JXL=OFF \
        -DWITH_SYSTEM_LIBRAW=OFF
    "$CMAKE_BIN" --build "$build_dir" -j"$JOBS" --target rawengine

    local engine_archive="$build_dir/rtengine/librtengine.a"
    local libraw_archive="$build_dir/external/libraw/lib/.libs/libraw_r.a"
    local cjson_archive="$build_dir/external/libcjson.a"
    local jpeg_ijg_archive="$build_dir/external/libjpeg_ijg.a"
    local klt_archive="$build_dir/external/libklt.a"
    # FetchContent builds fmt inside the CMake tree, not deps_prefix/lib.
    # rtengine's PUBLIC link dependency is not absorbed into a static archive.
    local fmt_archive="$build_dir/_deps/fmt-build/libfmt.a"
    if [[ ! -f "$built_archive" || ! -f "$engine_archive" || ! -f "$cjson_archive" || ! -f "$jpeg_ijg_archive" || ! -f "$klt_archive" ]]; then
        echo "[ERROR] Static engine archive or external component not found"
        exit 1
    fi
    if [[ ! -f "$libraw_archive" ]]; then
        echo "[ERROR] RawTherapee LibRaw archive not found: $libraw_archive"
        exit 1
    fi
    if [[ ! -f "$fmt_archive" ]]; then
        echo "[ERROR] Required iOS fmt archive not found: $fmt_archive"
        exit 1
    fi

    # A static library does not absorb its static dependencies at link time.
    # Merge the public wrapper, rtengine, and all direct-prefix static
    # dependencies into one consumer-facing archive. This keeps the integration
    # package small and avoids exposing the dependency build prefix to users.
    local dependency_libs=()
    local dependency_lib
    for dependency_lib in "$deps_prefix"/lib/*.a; do
        [[ -f "$dependency_lib" ]] || continue
        # RawTherapee uses the regular JPEG API. TurboJPEG ships a second
        # copy of the same jpeg_* core objects; ImgDecodeThirdParty owns the
        # TurboJPEG API separately, so do not duplicate that core here.
        [[ "$(basename "$dependency_lib")" == "libturbojpeg.a" ]] && continue
        # Use the fmt built for this slice, never a second prefix copy.
        [[ "$(basename "$dependency_lib")" == "libfmt.a" ]] && continue
        dependency_libs+=("$dependency_lib")
    done
    libtool -static -o "$archive" \
        "$built_archive" "$engine_archive" "$cjson_archive" "$jpeg_ijg_archive" "$klt_archive" \
        "$libraw_archive" "$fmt_archive" "${dependency_libs[@]}"

    # Archive creation alone does not detect missing transitive symbols. Link
    # (but do not run) a consumer before packaging/installing the XCFramework.
    local linkcheck_source="$build_dir/rawengine_linkcheck.cpp"
    local linkcheck_binary="$build_dir/rawengine_linkcheck"
    printf '%s\n' '#include "raw_engine.h"' \
        'int main() { return rte_api_version() > 0 ? 0 : 1; }' > "$linkcheck_source"
    xcrun --sdk "$sdk" clang++ -arch "$arch" -isysroot "$sdk_path" \
        "-miphoneos-version-min=$IOS_DEPLOYMENT_TARGET" \
        -I"$OUTPUT_DIR/include" "$linkcheck_source" "$archive" \
        -framework Foundation -framework CoreFoundation -liconv -lz -lresolv \
        -o "$linkcheck_binary"
    echo "[verify] $slice consumer link passed"
    printf '%s\n' "$archive"
}

build_slice iphoneos arm64 ios-arm64
DEVICE_LIB="$BUILD_ROOT/ios-arm64/rtengine/libtherapee.a"

rm -rf "$XCFRAMEWORK_DIR"
xcodebuild -create-xcframework \
    -library "$DEVICE_LIB" -headers "$OUTPUT_DIR/include" \
    -output "$XCFRAMEWORK_DIR"

if [[ -n "$RAWENGINE_INSTALL_DIR" ]]; then
    INSTALL_XCFRAMEWORK="$RAWENGINE_INSTALL_DIR/RawEngine.xcframework"
    mkdir -p "$RAWENGINE_INSTALL_DIR/include"
    rm -rf "$INSTALL_XCFRAMEWORK"
    xcodebuild -create-xcframework \
        -library "$DEVICE_LIB" -headers "$OUTPUT_DIR/include" \
        -output "$INSTALL_XCFRAMEWORK"
    cp "$OUTPUT_DIR/include/"*.h "$RAWENGINE_INSTALL_DIR/include/"
    echo "Installed RawEngine integration package:"
    echo "  $RAWENGINE_INSTALL_DIR"
fi

RTDATA_DIR="$RT_DIR/rtdata"
for dir in dcpprofiles external iccprofiles profiles; do
    [[ -d "$RTDATA_DIR/$dir" ]] && cp -R "$RTDATA_DIR/$dir" "$OUTPUT_DIR/resource/"
done
for file in cammatrices.json dcraw.json rt.json; do
    [[ -f "$RTDATA_DIR/$file" ]] && cp "$RTDATA_DIR/$file" "$OUTPUT_DIR/resource/"
done
for build_dir in "$BUILD_ROOT/ios-arm64"; do
    if [[ -f "$build_dir/rtengine/camconst.json" ]]; then
        cp "$build_dir/rtengine/camconst.json" "$OUTPUT_DIR/resource/"
        break
    fi
done
[[ -d "$RTDATA_DIR/languages" ]] && cp -R "$RTDATA_DIR/languages" "$OUTPUT_DIR/resource/"

echo ""
echo "Static RawEngine XCFramework created:"
echo "  $XCFRAMEWORK_DIR"
echo "Resources:"
echo "  $OUTPUT_DIR/resource"
