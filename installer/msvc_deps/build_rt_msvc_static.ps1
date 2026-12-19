# =============================================================================
# Release static engine, /MD by default. The six archives shared with
# ImgDecodec are built here, excluded from the merge and shipped separately.
# Only explicit -Runtime MT uses the legacy PhotoEditor overlay.
# Ship libomp.dll alongside the consumer; /MD also needs the VC runtime.
#
# Usage:
#   powershell -File build_rt_msvc_static.ps1 [-Clean] [-Install] [-SelfContained]
# =============================================================================
param(
    [ValidateSet('MD','MT')][string]$Runtime = 'MD',
    [switch]$Clean,
    [switch]$Install,
    [switch]$SelfContained,
    # Keep going after failures and tee the full output to a log, for scope analysis.
    [switch]$CollectErrors
)
$ErrorActionPreference = "Stop"

$Prefix = ''
. (Join-Path $PSScriptRoot 'msvc_runtime.ps1')
$rt         = Split-Path $installer -Parent
$pkgconf    = "C:\pack\app\code\msys2\mingw64\bin\pkg-config.exe"

$pe       = "C:\pack\project\photo\PhotoEditor\src"
$peInc    = "$pe\lib\imgdecode\include"
$peLib    = "$pe\3rdparty\extra\imgdecode\windows"
$peZlib   = "$pe\3rdparty\3rdparty\zlib_1.3.1\libs\win64\zlib.lib"
$peRawDir = "$pe\3rdparty\extra\rawtherapee\windows\static$suffix"
$peMdDir  = "$peLib\md"
if ($Install -and $SelfContained) { throw '-Install requires the shared build' }

if ($SelfContained) {
    $prefix = $basePrefix
    $build  = Join-Path $rt "build_win_msvc_static$suffix"
    $out    = Join-Path $installer "output_win_msvc_sc$suffix"
} else {
    # Separate build dir: FindPkgConfig caches include paths per build tree.
    $prefix = Join-Path $installer "msvc-prefix-pe$suffix"
    $build  = Join-Path $rt "build_win_msvc_static_pe$suffix"
    $out    = Join-Path $installer "output_win_msvc$suffix"
}

if (-not (Test-Path "$basePrefix\lib")) { throw "dep prefix missing: $basePrefix (run build_deps.ps1 first)" }

# Libraries ImgDecodec links itself (lib/imgdecode/CMakeLists.txt IMGDECODEC_WIN_LIBS
# plus zlibimport). Names are the prefix's archives of the same projects.
$sharedArchives = @("exiv2.lib", "lcms2.lib", "tiff.lib", "tiffxx.lib", "jpeg-static.lib",
    "turbojpeg-static.lib", "turbojpeg.lib", "jpeg.lib",
    "libexpatMD.lib", "expat.lib", "zlibstatic.lib", "z.lib", "zlib.lib")
# ImgDecodec's third-party link line minus libraw (RT carries its own LibRaw).
$peArchives = @("avcodec", "avdevice", "avfilter", "avformat", "avutil", "bz2", "de265",
    "exiv2", "freeglut", "heif", "jasper", "jpeg-static", "lcms2", "libexpatMT",
    "libsharpyuv", "libwebp", "libwebpdecoder", "libwebpdemux", "libwebpmux", "lzma",
    "swresample", "swscale", "tiff", "turbojpeg-static", "x265-static", "zstd",
    "INIReader", "inih", "brotlicommon", "brotlidec", "brotlienc")

$mdShared = @("exiv2.lib", "lcms2.lib", "jpeg-static.lib", "tiff.lib", "libexpatMD.lib", "zlib.lib")
if (-not $SelfContained) {

    # Copy only inside RT; never mirror (purge) any PhotoEditor directory.
    & robocopy $basePrefix $prefix /E /NFL /NDL /NJH /NJS /NP | Out-Null
    if ($LASTEXITCODE -ge 8) { throw "robocopy $basePrefix -> $prefix failed ($LASTEXITCODE)" }
    $global:LASTEXITCODE = 0

    $peHeaders = @("zlib.h", "zconf.h", "tiff.h", "tiffio.h", "tiffconf.h", "tiffvers.h",
        "lcms2.h", "lcms2_plugin.h", "jpeglib.h", "jmorecfg.h", "jerror.h", "jconfig.h",
        "expat.h", "expat_external.h")
    if ($md) {
        $peHeaders += "expat_config.h", "tiffio.hxx"
        # The zlib 1.3.1 installer also emits a DLL import library named zlib.lib.
        Copy-Item "$prefix\lib\zlibstatic.lib" "$prefix\lib\zlib.lib" -Force
    } else {
        foreach ($p in @($peInc, $peLib, $peZlib)) { if (-not (Test-Path $p)) { throw "PhotoEditor dependency missing: $p" } }
        foreach ($h in $peHeaders) { Copy-Item "$peInc\$h" "$prefix\include\$h" -Force }
        if (Test-Path "$prefix\include\exiv2") { Remove-Item "$prefix\include\exiv2" -Recurse -Force }
        Copy-Item "$peInc\exiv2" "$prefix\include\exiv2" -Recurse -Force
        Remove-Item "$prefix\include\tiffio.hxx" -Force -ErrorAction SilentlyContinue
    }

    # build_deps.ps1 writes absolute prefix= lines; point the copies at the overlay.
    $from = '(?i)' + [regex]::Escape(($basePrefix -replace '\\', '/')) + '(?![-\w])'
    $fromBs = '(?i)' + [regex]::Escape($basePrefix) + '(?![-\w])'
    $to = $prefix -replace '\\', '/'
    foreach ($pc in Get-ChildItem "$prefix\lib\pkgconfig\*.pc") {
        $text = Get-Content $pc.FullName -Raw
        $new = ($text -replace $from, $to) -replace $fromBs, $to
        if ($new -ne $text) { Set-Content $pc.FullName $new -NoNewline -Encoding ASCII }
    }
    Write-Host "consumer prefix: $prefix (/$Runtime)"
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
# C3863/C2131, so use clang-cl (MSVC ABI, VLA allowed as an extension).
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

Write-Host "=== configure rawengine (MSVC, /$Runtime, static) ==="
$cxxflags = "/D_USE_MATH_DEFINES /D_M_X64 /D_AMD64_ /D_WIN64 /DNOMINMAX /EHsc " +
    "/DLIBRAW_BUILDLIB /DCONF_LENSFUN_STATIC /DGLIBMM_STATIC_LIB /DGIOMM_STATIC_LIB " +
    "/DCAIROMM_STATIC_LIB /DPANGOMM_STATIC_LIB /DATKMM_STATIC_LIB " +
    "/DGLIBMM_STATIC_COMPILATION /DGIOMM_STATIC_COMPILATION " +
    "/DCAIROMM_STATIC_COMPILATION /DPANGOMM_STATIC_COMPILATION /DATKMM_STATIC_COMPILATION " +
    "/DXML_STATIC"
# clang-cl defines _MSC_VER, but requires the dependent 'template' keyword.
# Select sigc++'s standard operator() spelling without editing cached headers.
if ($md) { $cxxflags += " /DSIGC_GCC_TEMPLATE_SPECIALIZATION_OPERATOR_OVERLOAD" }
$args = @(
    "-S", $rt, "-B", $build, "-G", "Ninja",
    "-DCMAKE_BUILD_TYPE=Release",
    "-DCMAKE_C_COMPILER=$env:CC",
    "-DCMAKE_CXX_COMPILER=$env:CXX",
    "-DCMAKE_MSVC_RUNTIME_LIBRARY=$cmakeRuntime",
    "-DCMAKE_POLICY_DEFAULT_CMP0091=NEW",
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
    "-DRAWENGINE_REQUIRE_JPEG80=ON",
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
if ($md) {
    $fmtCache = "$rt\build_win_msvc_static_pe\_deps\fmt-src"
    if (Test-Path "$fmtCache\CMakeLists.txt") {
        $args += "-DFETCHCONTENT_SOURCE_DIR_FMT=$fmtCache"
    }
}
& cmake @args
if ($LASTEXITCODE -ne 0) { throw "configure failed" }

Write-Host "=== build rawengine ==="
if ($CollectErrors) {
    $log = Join-Path $build "rt_clangcl_errors.log"
    & cmake --build $build --parallel --target rawengine -- -k 0 *>&1 | Tee-Object -FilePath $log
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
    "$build\external\cjson.lib",
    "$build\external\jpeg_ijg.lib",
    "$build\external\klt.lib",
    "$prefix\lib\libraw_r.lib",
    "$build\_deps\fmt-build\libfmt.lib",
    "$build\_deps\fmt-build\fmt.lib"
)
$inputs = @()
foreach ($c in $candidates) {
    if (-not (Test-Path $c)) { continue }
    if ($md -and $c -eq "$build\rtengine\rtengine.lib") {
        # Both targets compile raw_engine.cc. Keep the public API object from
        # RawEngine.lib only; never modify the Ninja-produced archive in place.
        $core = "$build\rtengine_core.lib"
        & lib /nologo "/out:$core" /remove:CMakeFiles/rtengine.dir/raw_engine.cc.obj $c
        if ($LASTEXITCODE) { throw "failed to separate rtengine core" }
        $inputs += $core
    } else { $inputs += $c }
}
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

function Assert-ReleaseCrt($paths) {
    $wrong = if ($md) { 'libc(p)?mt|MT_Static' } else { 'msvcp?rt|MD_Dynamic' }
    foreach ($i in $paths) {
        $directives = & dumpbin /nologo /directives $i
        if ($LASTEXITCODE) { throw "dumpbin failed: $i" }
        $bad = $directives -match "(?i)(DEFAULTLIB:`"?|RuntimeLibrary=)($wrong|msvcp?rtd|libc(p)?mtd|M[DT]d_)"
        if ($bad) { throw "Not Release /$Runtime : $i : $($bad[0])" }
        if ($md -and -not ($directives -match '(?i)DEFAULTLIB:"?msvcp?rt|RuntimeLibrary=MD_DynamicRelease')) {
            throw "Missing /MD directives (possible import archive): $i"
        }
    }
}
Assert-ReleaseCrt $inputs
Write-Host "merging $($inputs.Count) archive(s), all /$Runtime"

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
Copy-Item "$rt\external\libraw\libraw\*.h" "$out\include\libraw\" -Force

# ---------- runtime resources ----------
$rtdata = Join-Path $rt "rtdata"
foreach ($d in @("dcpprofiles", "external", "iccprofiles", "profiles", "languages")) {
    if (Test-Path "$rtdata\$d") { Copy-Item "$rtdata\$d" $out\resource -Recurse -Force }
}
foreach ($f in @("cammatrices.json", "dcraw.json", "rt.json")) {
    if (Test-Path "$rtdata\$f") { Copy-Item "$rtdata\$f" $out\resource -Force }
}
if (Test-Path "$build\rtengine\camconst.json") {
    Copy-Item "$build\rtengine\camconst.json" $out\resource -Force
}

# ---------- link check ----------
# Reference one API per shared archive so even unused libraries are tested.
$consumerLibs = @()
$probeArgs = @()
if ($md -and -not $SelfContained) {
    foreach ($n in $mdShared) {
        $p = Join-Path "$prefix\lib" $n
        if (-not (Test-Path $p)) { throw "shared archive missing: $p" }
        $consumerLibs += $p
    }
    Assert-ReleaseCrt $consumerLibs
    $probeArgs = @('/DPROBE_SHARED', '/DXML_STATIC', "/I$prefix\include")
} elseif (-not $SelfContained) {
    foreach ($n in $peArchives) {
        $p = "$peLib\$n.lib"
        if (Test-Path $p) { $consumerLibs += $p } else { Write-Host "warning: ImgDecodec archive missing: $p" }
    }
    $consumerLibs += $peZlib
}
$src = Join-Path $build "rawengine_linkcheck.cpp"
@'
#include "raw_engine.h"
#ifdef PROBE_SHARED
#include <cstdio>
#include <exiv2/exiv2.hpp>
#include <lcms2.h>
#include <jpeglib.h>
#include <tiffio.h>
#include <expat.h>
#include <zlib.h>
#endif
int main() {
#ifdef PROBE_SHARED
    jpeg_error_mgr err{};
    if (!jpeg_std_error(&err) || !TIFFGetVersion() || !XML_ExpatVersion() ||
        !zlibVersion() || !cmsGetEncodedCMMversion() || !Exiv2::versionNumber()) return 2;
#endif
    return rte_api_version() == RTE_API_VERSION ? 0 : 1;
}
'@ | Set-Content $src -Encoding ASCII
& cl /nologo "/$Runtime" /O2 /DNDEBUG /std:c++17 /EHsc /DRAWENGINE_STATIC /utf-8 /I"$out\include" @probeArgs `
    $src $target /Fo"$build\rawengine_linkcheck.obj" /Fe"$build\rawengine_linkcheck.exe" `
    @consumerLibs "$out\lib\libomp.lib" @syslibs
if ($LASTEXITCODE -ne 0) { throw "consumer link check failed (unresolved symbols above)" }
Write-Host "consumer link check passed (/$Runtime)"
$imports = & dumpbin /nologo /dependents "$build\rawengine_linkcheck.exe" |
    Where-Object { $_ -match '^\s+\S+\.dll\s*$' } | ForEach-Object { $_.Trim() }
Write-Host ("linkcheck imports: " + ($imports -join ", "))
if ($md) {
    $env:Path = "$out\bin;$env:Path"
    $info = New-Object Diagnostics.ProcessStartInfo
    $info.FileName = "$build\rawengine_linkcheck.exe"
    $info.WorkingDirectory = $build
    $info.UseShellExecute = $false
    $probe = [Diagnostics.Process]::Start($info)
    if (-not $probe.WaitForExit(30000)) { $probe.Kill(); throw "consumer startup timed out" }
    if ($probe.ExitCode -ne 0) { throw "consumer failed: $($probe.ExitCode)" }
    Write-Host 'consumer startup and API check passed'
}

if ($Install) {
    # windows/lib/libtherapee.lib is the DLL build's import library; the static
    # engine gets its own tree so both stay usable.
    foreach ($d in @("lib", "bin", "include")) {
        New-Item -ItemType Directory -Force -Path "$peRawDir\$d" | Out-Null
    }
    Copy-Item $target "$peRawDir\lib" -Force
    Copy-Item "$out\lib\libomp.lib" "$peRawDir\lib" -Force
    Copy-Item "$out\bin\libomp.dll" "$peRawDir\bin" -Force
    foreach ($h in @('raw_engine.h','rawengine_types.h','raw_engine_error_def.h')) {
        Copy-Item "$out\include\$h" "$peRawDir\include" -Force
    }
    New-Item -ItemType Directory -Force -Path "$peRawDir\include\libraw" | Out-Null
    Copy-Item "$out\include\libraw\*.h" "$peRawDir\include\libraw" -Force
    if ($md) {
        New-Item -ItemType Directory -Force -Path "$peMdDir\lib", "$peMdDir\include" | Out-Null
        Copy-Item $consumerLibs "$peMdDir\lib" -Force
        foreach ($h in $peHeaders) { Copy-Item "$prefix\include\$h" "$peMdDir\include" -Force }
        Copy-Item "$prefix\include\exiv2" "$peMdDir\include" -Recurse -Force
        Write-Host "installed six /MD archives and headers to $peMdDir"
    }
    Write-Host "installed to $peRawDir (lib, bin, include)"
}

$mb = [math]::Round((Get-Item $target).Length / 1MB, 2)
Write-Host "=== merged /$Runtime static engine ==="
Write-Host "  $target ($mb MB)"
Write-Host "  openmp:    $out\lib\libomp.lib + $out\bin\libomp.dll"
Write-Host "  headers:   $out\include"
Write-Host "  resources: $out\resource"
