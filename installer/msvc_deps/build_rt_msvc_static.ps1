# =============================================================================
# build_rt_msvc_static.ps1 - build rawengine as a SINGLE /MT static library.
#
# Consumes the prefix produced by build_deps.ps1 (installer/msvc-prefix) and
# merges libRawEngine + librtengine + vendored LibRaw + fmt + every dependency
# .lib into installer/output_win_msvc/lib/libtherapee.lib via MSVC lib.exe.
#
# The result is /MT (static CRT) and is meant to be linked into ImgDecodec.dll.
# ImgDecodec already links its own exiv2/lcms2/libtiff/libjpeg/expat/zlib, so
# by default RT is compiled against PhotoEditor's copies of those headers and
# the six libraries are left out of the merge: one copy each in ImgDecodec.dll,
# never two versions of the same symbols. -SelfContained merges RT's own copies
# instead (for a standalone consumer).
#
# The only runtime DLL is LLVM's OpenMP runtime: consumers link lib/libomp.lib
# and ship bin/libomp.dll.
#
# Usage:
#   powershell -File build_rt_msvc_static.ps1 [-Clean] [-Install] [-SelfContained]
# =============================================================================
param(
    [switch]$Clean,
    [switch]$Install,
    [switch]$SelfContained,
    # Keep going after failures and tee the full output to a log, for scope analysis.
    [switch]$CollectErrors
)
$ErrorActionPreference = "Stop"

$installer  = Split-Path $PSScriptRoot -Parent
$rt         = Split-Path $installer -Parent
$basePrefix = Join-Path $installer "msvc-prefix"
$pkgconf    = "C:\pack\app\code\msys2\mingw64\bin\pkg-config.exe"

$pe       = "C:\pack\project\photo\PhotoEditor\src"
$peInc    = "$pe\lib\imgdecode\include"
$peLib    = "$pe\3rdparty\extra\imgdecode\windows"
$peZlib   = "$pe\3rdparty\3rdparty\zlib_1.3.1\libs\win64\zlib.lib"
$peRawDir = "$pe\3rdparty\extra\rawtherapee\windows\static"

if ($SelfContained) {
    $prefix = $basePrefix
    $build  = Join-Path $rt "build_win_msvc_static"
    $out    = Join-Path $installer "output_win_msvc_sc"
} else {
    # Separate build dir: FindPkgConfig caches include paths per build tree.
    $prefix = Join-Path $installer "msvc-prefix-pe"
    $build  = Join-Path $rt "build_win_msvc_static_pe"
    $out    = Join-Path $installer "output_win_msvc"
}

if (-not (Test-Path "$basePrefix\lib")) { throw "dep prefix missing: $basePrefix (run build_deps.ps1 first)" }

# Libraries ImgDecodec links itself (lib/imgdecode/CMakeLists.txt IMGDECODEC_WIN_LIBS
# plus zlibimport). Names are the prefix's archives of the same projects.
$sharedArchives = @("exiv2.lib", "lcms2.lib", "tiff.lib", "tiffxx.lib", "jpeg-static.lib",
    "libexpatMD.lib", "expat.lib", "zlibstatic.lib", "z.lib", "zlib.lib")
# ImgDecodec's third-party link line minus libraw (RT carries its own LibRaw).
$peArchives = @("avcodec", "avdevice", "avfilter", "avformat", "avutil", "bz2", "de265",
    "exiv2", "freeglut", "heif", "jasper", "jpeg-static", "lcms2", "libexpatMT",
    "libsharpyuv", "libwebp", "libwebpdecoder", "libwebpdemux", "libwebpmux", "lzma",
    "swresample", "swscale", "tiff", "turbojpeg-static", "x265-static", "zstd",
    "INIReader", "inih", "brotlicommon", "brotlidec", "brotlienc")

if (-not $SelfContained) {
    foreach ($p in @($peInc, $peLib, $peZlib)) { if (-not (Test-Path $p)) { throw "PhotoEditor dependency missing: $p" } }

    # Overlay prefix = msvc-prefix with PhotoEditor's headers for the shared six.
    # robocopy /MIR also restores files the previous overlay replaced.
    & robocopy $basePrefix $prefix /MIR /NFL /NDL /NJH /NJS /NP | Out-Null
    if ($LASTEXITCODE -ge 8) { throw "robocopy $basePrefix -> $prefix failed ($LASTEXITCODE)" }
    $global:LASTEXITCODE = 0

    $peHeaders = @("zlib.h", "zconf.h", "tiff.h", "tiffio.h", "tiffconf.h", "tiffvers.h",
        "lcms2.h", "lcms2_plugin.h", "jpeglib.h", "jmorecfg.h", "jerror.h", "jconfig.h",
        "expat.h", "expat_external.h")
    foreach ($h in $peHeaders) { Copy-Item "$peInc\$h" "$prefix\include\$h" -Force }
    if (Test-Path "$prefix\include\exiv2") { Remove-Item "$prefix\include\exiv2" -Recurse -Force }
    Copy-Item "$peInc\exiv2" "$prefix\include\exiv2" -Recurse -Force
    # tiffio.hxx is libtiff 4.7's C++ header; the shared tiff.lib is 4.5.1 without tiffxx.
    Remove-Item "$prefix\include\tiffio.hxx" -Force -ErrorAction SilentlyContinue

    # build_deps.ps1 writes absolute prefix= lines; point the copies at the overlay.
    $from = '(?i)' + [regex]::Escape(($basePrefix -replace '\\', '/')) + '(?![-\w])'
    $fromBs = '(?i)' + [regex]::Escape($basePrefix) + '(?![-\w])'
    $to = $prefix -replace '\\', '/'
    foreach ($pc in Get-ChildItem "$prefix\lib\pkgconfig\*.pc") {
        $text = Get-Content $pc.FullName -Raw
        $new = ($text -replace $from, $to) -replace $fromBs, $to
        if ($new -ne $text) { Set-Content $pc.FullName $new -NoNewline -Encoding ASCII }
    }
    Write-Host "overlay prefix: $prefix (exiv2/lcms2/tiff/jpeg/expat/zlib headers from $peInc)"
}

# Upstream glibmmconfig.h defines GLIBMM_DLL for every _MSC_VER build, which
# turns each Glib:: call in RT into an unresolvable __imp_* reference.
$gmcfg = "$prefix\lib\glibmm-2.4\include\glibmmconfig.h"
if ((Test-Path $gmcfg) -and ((Get-Content $gmcfg -Raw) -match '(?m)^#  define GLIBMM_DLL 1')) {
    throw "glibmmconfig.h still forces GLIBMM_DLL; rerun build_deps.ps1 -Only glibmm -Force with the patched glibmmconfig.h.meson"
}

. (Join-Path $PSScriptRoot "msvc_env.ps1")

# pkg-config must resolve against our prefix only, and must expand Libs.private
# so the static link is closed.
$env:PKG_CONFIG_LIBDIR = "$prefix\lib\pkgconfig"
$env:PKG_CONFIG_PATH   = "$prefix\lib\pkgconfig"

# UpdateInfo.cmake does find_program(SHELL bash) and LibRaw.cmake shells out to
# cp/libtool, so MSYS2's usr/bin must be on PATH. vcvars already put cl first;
# pin CC/CXX so the extra PATH entries cannot switch the compiler to gcc.
# RT's sources use C99 VLAs (e.g. double x[100*nfactor]) which cl rejects with
# C3863/C2131, so build with clang-cl (/MT, MSVC ABI, VLA allowed as an extension).
$llvm = "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Tools\Llvm\x64\bin"
$env:CC  = "$llvm\clang-cl.exe"
$env:CXX = "$llvm\clang-cl.exe"
$env:Path = "$env:Path;C:\pack\app\code\msys2\usr\bin"

# clang-cl emits LLVM OpenMP (__kmpc_*) calls, which vcomp140.dll does not
# implement. MSVC has no static OpenMP runtime, and the libomp140 DLL that VS
# ships is debug_nonredist only, so use LLVM's own Apache-2.0 libomp.dll.
$ompLib = Join-Path (Split-Path $llvm -Parent) "lib\libomp.lib"
$ompDll = Join-Path $llvm "libomp.dll"
foreach ($p in @($ompLib, $ompDll)) { if (-not (Test-Path $p)) { throw "OpenMP runtime missing: $p" } }

# Windows system libraries the merged archive needs from its consumer:
# psapi (exiv2 EnumProcessModules), dnsapi (gio DnsQuery_UTF8), the rest glib/gio.
$syslibs = @("ws2_32.lib", "shlwapi.lib", "ole32.lib", "oleaut32.lib", "user32.lib",
    "gdi32.lib", "advapi32.lib", "iphlpapi.lib", "shell32.lib", "uuid.lib",
    "secur32.lib", "crypt32.lib", "bcrypt.lib", "dwmapi.lib", "psapi.lib", "dnsapi.lib")

if ($Clean) {
    foreach ($d in @($build, $out)) { if (Test-Path $d) { Remove-Item $d -Recurse -Force } }
}
New-Item -ItemType Directory -Force -Path "$out\lib", "$out\bin", "$out\include", "$out\resource" | Out-Null

Write-Host "=== configure rawengine (MSVC, /MT, static) ==="
$cxxflags = "/D_USE_MATH_DEFINES /D_M_X64 /D_AMD64_ /D_WIN64 /DNOMINMAX /EHsc " +
    "/DLIBRAW_BUILDLIB /DCONF_LENSFUN_STATIC /DGLIBMM_STATIC_LIB /DGIOMM_STATIC_LIB " +
    "/DCAIROMM_STATIC_LIB /DPANGOMM_STATIC_LIB /DATKMM_STATIC_LIB " +
    "/DGLIBMM_STATIC_COMPILATION /DGIOMM_STATIC_COMPILATION " +
    "/DCAIROMM_STATIC_COMPILATION /DPANGOMM_STATIC_COMPILATION /DATKMM_STATIC_COMPILATION " +
    "/DXML_STATIC"
$args = @(
    "-S", $rt, "-B", $build, "-G", "Ninja",
    "-DCMAKE_BUILD_TYPE=Release",
    "-DCMAKE_C_COMPILER=clang-cl",
    "-DCMAKE_CXX_COMPILER=clang-cl",
    "-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded",
    "-DCMAKE_PREFIX_PATH=$prefix",
    "-DCMAKE_FIND_ROOT_PATH=$prefix",
    "-DCMAKE_FIND_ROOT_PATH_MODE_LIBRARY=ONLY",
    "-DCMAKE_FIND_ROOT_PATH_MODE_INCLUDE=ONLY",
    "-DCMAKE_FIND_ROOT_PATH_MODE_PACKAGE=ONLY",
    "-DCMAKE_FIND_ROOT_PATH_MODE_PROGRAM=NEVER",
    "-DPKG_CONFIG_EXECUTABLE=$pkgconf",
    # Make FindPkgConfig call `pkg-config --static` so IMPORTED_TARGET carries
    # the full transitive link line.
    "-DPKG_CONFIG_ARGN=--static",
    "-DRAWENGINE_ONLY=ON",
    "-DRAWENGINE_STATIC=ON",
    "-DBUILD_SHARED=OFF",
    "-DWITH_SYSTEM_LIBRAW=ON",
    "-DWITH_SYSTEM_FMT=OFF",
    "-DWITH_JXL=OFF",
    "-DOPTION_OMP=ON",
    # FIND_ROOT_PATH_MODE_LIBRARY=ONLY hides libomp.lib from FindOpenMP, so
    # hand it the result directly.
    "-DOpenMP_C_FLAGS=-Xclang -fopenmp",
    "-DOpenMP_CXX_FLAGS=-Xclang -fopenmp",
    "-DOpenMP_C_LIB_NAMES=libomp",
    "-DOpenMP_CXX_LIB_NAMES=libomp",
    "-DOpenMP_libomp_LIBRARY=$ompLib",
    # RTENGINE_CXX_FLAGS defaults to a GCC-only flag; cl rejects -ftree-vectorize.
    "-DRTENGINE_CXX_FLAGS=",
    # RT relies on GCC's permissive C++14 (CTAD without /std:c++17, VLA in C++);
    # clang-cl needs an explicit standard or lsq.h's static_assert fails.
    "-DCMAKE_CXX_STANDARD=17",
    "-DCMAKE_CXX_STANDARD_REQUIRED=ON",
    # lsq.h aborts unless this is defined before <cmath>.
    # NOMINMAX: <windows.h> (pulled in via glib) defines min/max macros that
    # rewrite RT's std::max/std::min calls into garbage.
    # The *_STATIC / BUILDLIB macros stop the dependency headers from declaring
    # their symbols dllimport, which would leave every call as __imp_*.
    "-DCMAKE_CXX_FLAGS=$cxxflags",
    # clang-cl does not predefine the MSVC arch macros, so the Windows SDK's
    # winnt.h aborts with "Must define a target architecture" in every TU that
    # pulls in <windows.h> (glib, gstdio, ...).
    "-DCMAKE_C_FLAGS=/D_M_X64 /D_AMD64_ /D_WIN64 /DNOMINMAX /DXML_STATIC"
)
& cmake @args
if ($LASTEXITCODE -ne 0) { throw "configure failed" }

Write-Host "=== build rawengine ==="
if ($CollectErrors) {
    $log = Join-Path $PSScriptRoot "build\rt_clangcl_errors.log"
    & cmake --build $build --parallel -- -k 0 *>&1 | Tee-Object -FilePath $log
    Write-Host "full log: $log"
} else {
    & cmake --build $build --parallel --target rawengine
}
if ($LASTEXITCODE -ne 0) { throw "build failed" }
# ---------- collect archives to merge ----------
$candidates = @(
    # Both RT archives are needed: rtengine.lib (145 members) lacks options.cc.obj,
    # RawEngine.lib (6 members) is the only one carrying it - without it every
    # Options::* reference from raw_engine.cc.obj stays unresolved.
    "$build\rtengine\librtengine.lib",
    "$build\rtengine\rtengine.lib",
    "$build\rtengine\RawEngine.lib",
    "$build\rtengine\libraw\lib\libraw_r.lib",
    "$build\rtengine\libraw\lib\libraw.lib",
    "$build\_deps\fmt-build\libfmt.lib",
    "$build\_deps\fmt-build\fmt.lib"
)
$inputs = @()
foreach ($c in $candidates) { if (Test-Path $c) { $inputs += $c } }
# png16.lib / z.lib / expat.lib are build_deps.ps1 copies of libpng16_static.lib,
# zlibstatic.lib and libexpatMD.lib under the names pkg-config asks for; merging
# both would put every object in twice.
$aliases = @("expat.lib", "png16.lib", "z.lib")
$skip = $aliases
if (-not $SelfContained) { $skip += $sharedArchives }
# Skip DLL import libraries (zlib 1.3.1 always builds zlib.dll + zlib.lib next to
# zlibstatic.lib): their members are named after the .dll, and merging one would
# make the consumer load that DLL.
foreach ($f in Get-ChildItem "$prefix\lib\*.lib") {
    if ($skip -contains $f.Name) {
        if (-not ($aliases -contains $f.Name)) { Write-Host "leave to ImgDecodec: $($f.Name)" }
        continue
    }
    $members = & lib /nologo /list $f.FullName
    if ($members | Where-Object { $_ -match '\.dll$' }) {
        Write-Host "skip import library $($f.Name)"
        continue
    }
    $inputs += $f.FullName
}
$inputs = $inputs | Sort-Object -Unique
if ($inputs.Count -eq 0) { throw "no .lib inputs found under $build" }

# An /MD object asks for MSVCRT via a /DEFAULTLIB directive and references the
# CRT through __imp_*; the /MT consumer then either fails (__imp_clock,
# __imp_modf have no static counterpart) or silently mixes two CRTs.
function Find-MdArchives($paths) {
    $hits = @()
    foreach ($i in $paths) {
        $hit = & dumpbin /nologo /directives $i |
            Select-String -Pattern '(?i)/DEFAULTLIB:"?msvcp?rt' | Select-Object -First 1
        if ($hit) {
            $hits += "$i  [modified $((Get-Item $i).LastWriteTime.ToString('s'))]  $($hit.Line.Trim())"
        }
    }
    return $hits
}
$mdInputs = Find-MdArchives $inputs
if ($mdInputs.Count -gt 0) {
    Write-Host "inputs compiled /MD (dynamic CRT):"
    foreach ($m in $mdInputs) { Write-Host "  $m" }
    throw "rebuild the /MD inputs listed above with /MT before merging"
}
Write-Host ("merging {0} archive(s), all /MT" -f $inputs.Count)

$target = Join-Path $out "lib\libtherapee.lib"
if (Test-Path $target) { Remove-Item $target -Force }
# lib.exe merges members of every input archive; chunk to stay under the
# command-line length limit.
$chunk = 300
for ($i = 0; $i -lt $inputs.Count; $i += $chunk) {
    $slice = $inputs[$i..([Math]::Min($i + $chunk - 1, $inputs.Count - 1))]
    & lib /nologo "/out:$target" /machine:x64 @slice
    if ($LASTEXITCODE -ne 0) { throw "lib.exe failed at offset $i" }
}
Copy-Item $ompLib "$out\lib" -Force
Copy-Item $ompDll "$out\bin" -Force
# ---------- headers ----------
Copy-Item "$rt\rtengine\raw_engine.h" $out\include -Force
Copy-Item "$rt\rtengine\rawengine_types.h" $out\include -Force
Copy-Item "$rt\rtengine\raw_engine_error_def.h" $out\include -Force
New-Item -ItemType Directory -Force -Path "$out\include\libraw" | Out-Null
Copy-Item "$rt\rtengine\libraw\libraw\*.h" "$out\include\libraw\" -Force

# ---------- runtime resources ----------
$rtdata = Join-Path $rt "rtdata"
foreach ($d in @("dcpprofiles", "iccprofiles", "profiles", "languages")) {
    if (Test-Path "$rtdata\$d") { Copy-Item "$rtdata\$d" $out\resource -Recurse -Force }
}
foreach ($f in @("cammatrices.json", "dcraw.json", "rt.json")) {
    if (Test-Path "$rtdata\$f") { Copy-Item "$rtdata\$f" $out\resource -Force }
}
if (Test-Path "$build\rtengine\camconst.json") {
    Copy-Item "$build\rtengine\camconst.json" $out\resource -Force
}

# ---------- link check ----------
# Link (do not run) an /MT consumer to prove the archive is self-contained, or,
# in the shared mode, closed by exactly ImgDecodec's own third-party libraries.
$consumerLibs = @()
if (-not $SelfContained) {
    foreach ($n in $peArchives) {
        $p = "$peLib\$n.lib"
        if (Test-Path $p) { $consumerLibs += $p } else { Write-Host "warning: ImgDecodec archive missing: $p" }
    }
    $consumerLibs += $peZlib
    $peMd = Find-MdArchives $consumerLibs
    foreach ($m in $peMd) { Write-Host "warning: ImgDecodec dependency is /MD: $m" }
}
$src = Join-Path $build "rawengine_linkcheck.cpp"
@'
#include "raw_engine.h"
int main() { return rte_api_version() > 0 ? 0 : 1; }
'@ | Set-Content $src -Encoding ASCII
& cl /nologo /MT /EHsc /DRAWENGINE_STATIC /source-charset:utf-8 /I"$out\include" $src $target /Fe"$build\rawengine_linkcheck.exe" `
    @consumerLibs "$out\lib\libomp.lib" @syslibs
if ($LASTEXITCODE -ne 0) { throw "consumer link check failed (unresolved symbols above)" }
Write-Host "consumer link check passed (/MT)"
# The only DLL the consumer may import beyond the OS is libomp.dll.
$imports = & dumpbin /nologo /dependents "$build\rawengine_linkcheck.exe" |
    Where-Object { $_ -match '^\s+\S+\.dll\s*$' } | ForEach-Object { $_.Trim() }
Write-Host ("linkcheck imports: " + ($imports -join ", "))

if ($Install) {
    if ($SelfContained) { throw "-Install ships the ImgDecodec-shared build; drop -SelfContained" }
    # windows/lib/libtherapee.lib is the DLL build's import library; the static
    # engine gets its own tree so both stay usable.
    foreach ($d in @("lib", "bin", "include")) {
        New-Item -ItemType Directory -Force -Path "$peRawDir\$d" | Out-Null
    }
    Copy-Item $target "$peRawDir\lib" -Force
    Copy-Item "$out\lib\libomp.lib" "$peRawDir\lib" -Force
    Copy-Item "$out\bin\libomp.dll" "$peRawDir\bin" -Force
    Copy-Item "$out\include\*" "$peRawDir\include" -Recurse -Force
    Write-Host "installed to $peRawDir (lib, bin, include)"
    Write-Host "configure PhotoEditor with -DPHOTOEDITOR_RAWTHERAPEE_STATIC=ON to consume it"
}

$mb = [math]::Round((Get-Item $target).Length / 1MB, 2)
Write-Host "=== merged /MT static engine ==="
Write-Host "  $target ($mb MB)"
Write-Host "  openmp:    $out\lib\libomp.lib + $out\bin\libomp.dll"
Write-Host "  headers:   $out\include"
Write-Host "  resources: $out\resource"
