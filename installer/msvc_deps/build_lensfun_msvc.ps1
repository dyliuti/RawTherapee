# Build lensfun as a static library with a generated CMake project.
#
# lensfun's own CMakeLists aborts right after project() under this toolchain, and
# the prefix therefore kept a stale /MD lensfun.lib, which poisoned the merged
# libtherapee.lib with dllimport (__imp_*) references. LibRaw was integrated the
# same way: generate a minimal CMakeLists and build that instead.
#
# Output: <prefix>/lib/{lensfun,tre_regex}.lib + include/lensfun + lib/lensfun.pc
param([ValidateSet('MD','MT')][string]$Runtime = 'MD', [string]$Prefix = '')
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'msvc_runtime.ps1')
. (Join-Path $PSScriptRoot 'msvc_env.ps1')

$Src    = Join-Path $srcdir 'lensfun'
$Work   = Join-Path $blddir 'lensfun-cmake'
New-Item -ItemType Directory -Force -Path "$Prefix\lib\pkgconfig", "$Prefix\include", $Work | Out-Null

# MSVC has no <regex.h>, so lensfun needs its bundled TRE regex (tre_regex).
# TRE's regex.h does #include "config.h" unconditionally; upstream resolves it to
# lensfun's generated config.h in the build root, which here lives in $Work.
# windows/auxfun.cpp defines _lf_get_database_dir(), which database.cpp calls on
# Windows; leaving it out leaves that symbol unresolved in the final link.
$cmake = @'
cmake_minimum_required(VERSION 3.15)
project(lensfun_static C CXX)
file(GLOB TRE_SRC "@LFSRC@/libs/regex/*.c")
add_library(tre_regex STATIC ${TRE_SRC})
target_include_directories(tre_regex PRIVATE
  "@LFSRC@/include/regex"
  "@LFSRC@/libs/regex"
  "@LFWORK@")
target_compile_definitions(tre_regex PRIVATE
  HAVE_SYS_TYPES_H TRE_REGEX_T_FIELD=value "TRE_VERSION=\"0.8.0\"" inline=_inline)
add_library(lensfun STATIC
  @LFSRC@/libs/lensfun/auxfun.cpp
  @LFSRC@/libs/lensfun/camera.cpp
  @LFSRC@/libs/lensfun/cpuid.cpp
  @LFSRC@/libs/lensfun/database.cpp
  @LFSRC@/libs/lensfun/lens.cpp
  @LFSRC@/libs/lensfun/mod-color.cpp
  @LFSRC@/libs/lensfun/mod-color-sse.cpp
  @LFSRC@/libs/lensfun/mod-color-sse2.cpp
  @LFSRC@/libs/lensfun/mod-coord.cpp
  @LFSRC@/libs/lensfun/mod-coord-sse.cpp
  @LFSRC@/libs/lensfun/mod-subpix.cpp
  @LFSRC@/libs/lensfun/modifier.cpp
  @LFSRC@/libs/lensfun/mount.cpp
  @LFSRC@/libs/lensfun/windows/auxfun.cpp
)
target_include_directories(lensfun PRIVATE
  "@LFSRC@/include"
  "@LFSRC@/include/lensfun"
  "@LFSRC@/include/regex"
  "@LFSRC@/libs/lensfun"
  "@LFWORK@"
  "@LFWORK@/lensfun"
  "$ENV{LF_GLIB_INCLUDE_DIRS}")
target_compile_definitions(lensfun PRIVATE
  CONF_LENSFUN_STATIC PLATFORM_WINDOWS
  "HAVE_GLIB=1")
target_compile_options(lensfun PRIVATE /DPLATFORM_WINDOWS /EHsc)
target_link_libraries(lensfun PRIVATE tre_regex)
set_target_properties(lensfun PROPERTIES OUTPUT_NAME lensfun)
'@
[IO.File]::WriteAllText((Join-Path $Work 'CMakeLists.txt'), $cmake.Replace('@LFSRC@', $Src.Replace('\', '/')).Replace('@LFWORK@', $Work.Replace('\', '/')), (New-Object Text.UTF8Encoding($false)))

$b = Join-Path $Work 'build'
# lensfun's CMake generates include/lensfun/config.h from a template; write it here.
$cfg = @'
#ifndef __CONFIG_H__
#define __CONFIG_H__
#define CONF_PACKAGE "lensfun"
#define CONF_VERSION "0.3.4.0"
#define PLATFORM_WINDOWS
#define CONF_DATADIR ""
#define SYSTEM_DB_UPDATE_PATH ""
#define DATABASE_SUBDIR "version_1"
#define CONF_LENSFUN_INTERNAL
#ifdef _MSC_VER
#define _USE_MATH_DEFINES
#endif
#define GLIB_VERSION_MIN_REQUIRED  GLIB_VERSION_2_32
#define GLIB_VERSION_MAX_ALLOWED  GLIB_VERSION_MIN_REQUIRED
#endif
'@
[IO.File]::WriteAllText((Join-Path $Work 'config.h'), $cfg, (New-Object Text.UTF8Encoding($false)))
# lensfun.h is generated from lensfun.h.in (version substitution only).
New-Item -ItemType Directory -Force -Path (Join-Path $Work 'lensfun') | Out-Null
$hdr = Get-Content "$Src\include\lensfun\lensfun.h.in" -Raw -Encoding UTF8
$hdr = $hdr.Replace('@VERSION_MAJOR@', '0').Replace('@VERSION_MINOR@', '3').Replace('@VERSION_MICRO@', '4').Replace('@VERSION_BUGFIX@', '0')
[IO.File]::WriteAllText((Join-Path $Work 'lensfun\lensfun.h'), $hdr, (New-Object Text.UTF8Encoding($false)))
$env:LF_GLIB_INCLUDE_DIRS = "$Prefix\include\glib-2.0;$Prefix\lib\glib-2.0\include;$Prefix\include"
& cmake -S $Work -B $b -G Ninja -DCMAKE_BUILD_TYPE=Release "-DCMAKE_INSTALL_PREFIX=$Prefix" "-DCMAKE_MSVC_RUNTIME_LIBRARY=$cmakeRuntime"
if ($LASTEXITCODE -ne 0) { throw 'lensfun configure failed' }
& cmake --build $b --parallel
if ($LASTEXITCODE -ne 0) { throw 'lensfun build failed' }

Copy-Item "$b\lensfun.lib" "$Prefix\lib\lensfun.lib" -Force
Copy-Item "$b\tre_regex.lib" "$Prefix\lib\tre_regex.lib" -Force
New-Item -ItemType Directory -Force -Path "$Prefix\include\lensfun" | Out-Null
Copy-Item "$Work\lensfun\lensfun.h" "$Prefix\include\lensfun\" -Force
@(
    "prefix=$($Prefix.Replace('\','/'))",
    'libdir=${prefix}/lib',
    'includedir=${prefix}/include',
    'Name: lensfun',
    'Description: Lens correction library',
    'Version: 0.3.4',
    'Requires.private: glib-2.0',
    'Libs: -L${libdir} -llensfun -ltre_regex',
    'Cflags: -I${includedir} -I${includedir}/lensfun'
) | Set-Content "$Prefix\lib\pkgconfig\lensfun.pc" -Encoding ASCII
Write-Host "lensfun + tre_regex static (/$Runtime) installed"
