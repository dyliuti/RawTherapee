#!/usr/bin/env bash
# =============================================================================
# build_win_static.sh — 把 rawengine 及全部三方依赖合并成单体静态库
#                         (installer/output_win_static/libtherapee.a)
#
# 与 build_mac_static.sh / build_ios.sh 等价：消费方只链一个 archive，
# 不再需要随包分发一堆 DLL。
#
# 依赖来源：MSYS2 ucrt64 的静态库（/ucrt64/lib/*.a）。用 `pkg-config --static`
# 让 IMPORTED_TARGET 展开完整传递依赖，配合 -DBUILD_SHARED_LIBS=OFF 全程静态。
#
# ⚠ CRT 说明（重要，别跳过）：
#   本脚本产出的是 **MinGW (ucrt64-gcc)** 目标码，运行期依赖 ucrtbase.dll，
#   即等价于 MSVC 的 /MD（动态 CRT），而不是 /MT。
#   真正的 /MT 需要 RawTherapee 与它全部三方依赖都用 MSVC/clang-cl + /MT 重编，
#   仓库里目前没有这套 MSVC 依赖前缀（imgdecode 的 /MT 依赖来自 lib_win.tgz
#   预编译包，不含 glibmm/cairo/lensfun 等 RT 依赖）。
#   因此当前产物只能链进 /MD 世界（PhotoEditor.exe / libutil 等）；
#   链进 /MT 的 ImgDecodec.dll 会得到 LNK2038 RuntimeLibrary 不匹配。
#
# 用法（在 MSYS2 ucrt64 shell 中运行）:
#   bash build_win_static.sh [--jobs N] [--clean]
#   RAWENGINE_INSTALL_DIR=/dst bash build_win_static.sh
# =============================================================================
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
RT_DIR="$(dirname "$SCRIPT_DIR")"
BUILD_DIR="$RT_DIR/build_win_static"
OUTPUT_DIR="$SCRIPT_DIR/output_win_static"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 4)}"
RAWENGINE_INSTALL_DIR="${RAWENGINE_INSTALL_DIR:-}"
DO_CLEAN=0

while [[ $# -gt 0 ]]; do
    case "$1" in
        --jobs)  JOBS="$2"; shift 2 ;;
        --clean) DO_CLEAN=1; shift ;;
        *) echo "[ERROR] Unknown option: $1"; exit 1 ;;
    esac
done

for tool in cmake ninja pkg-config ar; do
    command -v "$tool" >/dev/null 2>&1 || { echo "[ERROR] missing tool: $tool"; exit 1; }
done

[[ $DO_CLEAN -eq 1 ]] && rm -rf "$BUILD_DIR" "$OUTPUT_DIR"
mkdir -p "$OUTPUT_DIR/lib" "$OUTPUT_DIR/include" "$OUTPUT_DIR/resource"

echo "============================================================"
echo " rawengine WINDOWS static merge"
echo " RawTherapee : $RT_DIR"
echo " Build dir   : $BUILD_DIR"
echo " Output dir  : $OUTPUT_DIR"
echo "============================================================"

# ---------- 配置 ----------
# lunasvg 走 FetchContent；已有预取源码树时复用，避免联网 clone 失败。
LUNASVG_ARGS=()
LUNASVG_SRC="${LUNASVG_SRC:-$RT_DIR/build_ios/ios-arm64/_deps/lunasvg-src}"
if [[ -d "$LUNASVG_SRC" ]]; then
    echo "[cmake] Using prefetched lunasvg: $LUNASVG_SRC"
    LUNASVG_ARGS=(-DFETCHCONTENT_SOURCE_DIR_LUNASVG="$LUNASVG_SRC")
fi

# --static 让 pkg-config 输出 Libs.private 里的传递依赖，静态链才闭合。
export PKG_CONFIG="${PKG_CONFIG:-pkg-config --static}"

echo "[cmake] Configuring static engine ..."
cmake -S "$RT_DIR" -B "$BUILD_DIR" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_SHARED=OFF \
    -DRAWENGINE_ONLY=ON \
    -DRAWENGINE_STATIC=ON \
    -DWITH_SYSTEM_LIBRAW=OFF \
    -DWITH_SYSTEM_FMT=OFF \
    -DWITH_JXL=OFF \
    -DSVG_BACKEND=lunasvg \
    -DOPTION_OMP=OFF \
    "${LUNASVG_ARGS[@]}"
cmake --build "$BUILD_DIR" -j"$JOBS" --target rawengine

# ---------- 收集待合并的静态库 ----------
BUILT_ARCHIVE="$BUILD_DIR/rtengine/libRawEngine.a"
ENGINE_ARCHIVE="$BUILD_DIR/rtengine/librtengine.a"
LIBRAW_ARCHIVE="$BUILD_DIR/external/libraw/lib/.libs/libraw_r.a"
FMT_ARCHIVE="$BUILD_DIR/_deps/fmt-build/libfmt.a"
for a in "$BUILT_ARCHIVE" "$ENGINE_ARCHIVE" "$BUILD_DIR/external/libcjson.a" "$BUILD_DIR/external/libjpeg_ijg.a" "$BUILD_DIR/external/libklt.a" "$LIBRAW_ARCHIVE" "$FMT_ARCHIVE"; do
    [[ -f "$a" ]] || { echo "[ERROR] expected static archive missing: $a"; exit 1; }
done

ARCHIVES=("$BUILT_ARCHIVE" "$ENGINE_ARCHIVE" "$BUILD_DIR/external/libcjson.a" "$BUILD_DIR/external/libjpeg_ijg.a" "$BUILD_DIR/external/libklt.a" "$LIBRAW_ARCHIVE" "$FMT_ARCHIVE")
# ucrt64 前缀里全部 .a（turbojpeg 与 jpeg 核心重复，去掉）。
for dep in /ucrt64/lib/*.a; do
    [[ -f "$dep" ]] || continue
    [[ "$(basename "$dep")" == "libturbojpeg.a" ]] && continue
    ARCHIVES+=("$dep")
done
echo "[merge] $((${#ARCHIVES[@]})) archive(s) to merge"

# ---------- 合并 ----------
# GNU ar 不会递归吸收 .a，先逐个解包到独立目录（避免同名 .o 覆盖）再统一打包。
TMP_DIR="$BUILD_DIR/_merge_tmp"
rm -rf "$TMP_DIR"; mkdir -p "$TMP_DIR"
for a in "${ARCHIVES[@]}"; do
    d="$TMP_DIR/$(basename "$a" .a)"
    mkdir -p "$d"
    ( cd "$d" && ar x "$a" 2>/dev/null || true )
done

ARCHIVE="$OUTPUT_DIR/libtherapee.a"
rm -f "$ARCHIVE"
# 分批 append，规避 Windows 命令行长度上限。
mapfile -t OBJECTS < <(find "$TMP_DIR" -name '*.o' -print)
echo "[merge] ${#OBJECTS[@]} object file(s)"
CHUNK=400
for ((i = 0; i < ${#OBJECTS[@]}; i += CHUNK)); do
    ar crs "$ARCHIVE" "${OBJECTS[@]:$i:$CHUNK}"
done
rm -rf "$TMP_DIR"

# ---------- 头文件 ----------
cp "$RT_DIR/rtengine/raw_engine.h"           "$OUTPUT_DIR/include/"
cp "$RT_DIR/rtengine/rawengine_types.h"      "$OUTPUT_DIR/include/"
cp "$RT_DIR/rtengine/raw_engine_error_def.h" "$OUTPUT_DIR/include/"
mkdir -p "$OUTPUT_DIR/include/libraw"
cp "$RT_DIR/external/libraw/libraw"/*.h "$OUTPUT_DIR/include/libraw/"

# ---------- 运行时资源 ----------
RTDATA_DIR="$RT_DIR/rtdata"
for dir in dcpprofiles external iccprofiles profiles; do
    [[ -d "$RTDATA_DIR/$dir" ]] && cp -R "$RTDATA_DIR/$dir" "$OUTPUT_DIR/resource/"
done
for f in cammatrices.json dcraw.json rt.json; do
    [[ -f "$RTDATA_DIR/$f" ]] && cp "$RTDATA_DIR/$f" "$OUTPUT_DIR/resource/"
done
[[ -f "$BUILD_DIR/rtengine/camconst.json" ]] && cp "$BUILD_DIR/rtengine/camconst.json" "$OUTPUT_DIR/resource/"
[[ -d "$RTDATA_DIR/languages" ]] && cp -R "$RTDATA_DIR/languages" "$OUTPUT_DIR/resource/"

if [[ -n "$RAWENGINE_INSTALL_DIR" ]]; then
    mkdir -p "$RAWENGINE_INSTALL_DIR/lib" "$RAWENGINE_INSTALL_DIR/include"
    cp "$ARCHIVE" "$RAWENGINE_INSTALL_DIR/lib/"
    cp "$OUTPUT_DIR/include/"*.h "$RAWENGINE_INSTALL_DIR/include/"
    echo "Installed merged static engine to: $RAWENGINE_INSTALL_DIR"
fi

ARCHIVE_MB=$(du -m "$ARCHIVE" | awk '{print $1}')
echo ""
echo "Single merged static RawEngine archive created:"
echo "  $ARCHIVE (${ARCHIVE_MB} MB)"
echo "Headers:   $OUTPUT_DIR/include"
echo "Resources: $OUTPUT_DIR/resource"
echo ""
echo "Remember: MinGW/ucrt64 目标码 = 动态 CRT(/MD 等价)，不能链进 /MT 模块。"
