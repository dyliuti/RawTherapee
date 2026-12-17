# The vendored LibRaw is built by RT via autotools (cp/libtoolize/configure),
# which does not exist outside MSYS2. Its MSVC solution only has a /MD DLL
# config, so build the static archive from its sources with a generated
# CMake project instead.
#
# Output: <prefix>/lib/libraw_r.lib + include/libraw + libraw_r.pc
param([ValidateSet('MD','MT')][string]$Runtime = 'MD', [string]$Prefix = '')
$ErrorActionPreference = "Stop"

$installer = Split-Path $PSScriptRoot -Parent
. (Join-Path $PSScriptRoot 'msvc_runtime.ps1')
$src = Join-Path (Split-Path $installer -Parent) 'external\libraw'
$work = Join-Path $blddir "libraw-cmake"
New-Item -ItemType Directory -Force -Path "$Prefix\lib\pkgconfig", "$Prefix\include", $work | Out-Null

. (Join-Path $PSScriptRoot "msvc_env.ps1")

# No external codecs: RT links its own lcms2/zlib/jpeg and LibRaw's use of them
# is optional (same trade-off the Android path already makes).
# src/*/*_ph.cpp are LibRaw's placeholder stubs for a build without pre/post-
# processing or writers (dcraw_process returns LIBRAW_NOT_IMPLEMENTED there).
# Makefile.msvc never compiles them; globbing them in duplicates every symbol of
# raw2image/mem_image/aspect_ratio, and whichever copy the linker picks wins.
@(
    "cmake_minimum_required(VERSION 3.15)",
    "project(libraw_r C CXX)",
    "file(GLOB_RECURSE LIBRAW_SRC CONFIGURE_DEPENDS `"$($src -replace '\\','/')/src/*.c`" `"$($src -replace '\\','/')/src/*.cpp`")",
    'list(FILTER LIBRAW_SRC EXCLUDE REGEX "_ph\\.cpp$")',
    'add_library(libraw_r STATIC ${LIBRAW_SRC})',
    "target_include_directories(libraw_r PUBLIC `"$($src -replace '\\','/')`" PRIVATE `"$($src -replace '\\','/')/internal`")",
    "target_compile_definitions(libraw_r PRIVATE NO_JPEG NO_LCMS NO_JASPER LIBRAW_BUILDLIB)",
    "if(MSVC)",
    "  target_compile_options(libraw_r PRIVATE /EHsc /W0 /nologo)",
    "endif()",
    "set_target_properties(libraw_r PROPERTIES OUTPUT_NAME raw_r)"
) | Set-Content "$work\CMakeLists.txt" -Encoding ASCII

$b = Join-Path $work "build"
if (Test-Path $b) { Remove-Item $b -Recurse -Force }
& cmake -S $work -B $b -G Ninja `
    "-DCMAKE_BUILD_TYPE=Release" `
    "-DCMAKE_MSVC_RUNTIME_LIBRARY=$cmakeRuntime" `
    "-DCMAKE_INSTALL_PREFIX=$Prefix"
if ($LASTEXITCODE -ne 0) { throw "libraw configure failed" }
& cmake --build $b --parallel
if ($LASTEXITCODE -ne 0) { throw "libraw build failed" }

Copy-Item "$b\raw_r.lib" "$Prefix\lib\libraw_r.lib" -Force
New-Item -ItemType Directory -Force -Path "$Prefix\include\libraw" | Out-Null
Copy-Item "$src\libraw\*.h" "$Prefix\include\libraw\" -Force

$pfx = $Prefix -replace '\\', '/'
@(
    "prefix=$pfx",
    "exec_prefix=`${prefix}",
    "libdir=`${prefix}/lib",
    "includedir=`${prefix}/include",
    "",
    "Name: libraw_r",
    "Description: LibRaw (reentrant, static)",
    "Version: 0.21.4",
    "Libs: -L`${libdir} -lraw_r",
    "Cflags: -I`${includedir} -I`${includedir}/libraw"
) | Set-Content "$Prefix\lib\pkgconfig\libraw_r.pc" -Encoding ASCII

Write-Host ("libraw_r.lib: {0} MB" -f [math]::Round((Get-Item "$Prefix\lib\libraw_r.lib").Length / 1MB, 2))
