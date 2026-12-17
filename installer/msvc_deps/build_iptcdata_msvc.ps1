# libiptcdata 1.0.5 is autotools-only; compile its few .c files with cl/lib.
# Output: <prefix>/lib/libiptcdata.lib + include/libiptcdata + libiptcdata.pc
# Reuses android_build\dl\libiptcdata.tar.gz so no download URL has to be guessed.
param([ValidateSet('MD','MT')][string]$Runtime = 'MD', [string]$Prefix = '')
$ErrorActionPreference = "Stop"

$installer = Split-Path $PSScriptRoot -Parent
. (Join-Path $PSScriptRoot 'msvc_runtime.ps1')
New-Item -ItemType Directory -Force -Path "$Prefix\lib\pkgconfig", "$Prefix\include" | Out-Null

. (Join-Path $PSScriptRoot "msvc_env.ps1")

$dl  = "C:\pack\project\photo\android_build\dl\libiptcdata.tar.gz"
$arc = Join-Path $PSScriptRoot "dl\libiptcdata.tar.gz"
if (-not (Test-Path $arc)) {
    if (Test-Path $dl) { Copy-Item $dl $arc } else { throw "libiptcdata.tar.gz not found ($dl)" }
}
$work = Join-Path $srcdir "libiptcdata"
if (-not (Test-Path "$work\libiptcdata\iptc.c")) {
    if (Test-Path $work) { Remove-Item $work -Recurse -Force }
    New-Item -ItemType Directory -Force -Path $work | Out-Null
    tar -xf $arc -C $work --strip-components=1
}
$s = Join-Path $work "libiptcdata"

# Minimal stand-ins for the autotools-generated headers (NLS off -> i18n.h no-ops).
$cfg = @(
    "#ifndef CONFIG_H",
    "#define CONFIG_H",
    "#define VERSION ""1.0.5""",
    "#define GETTEXT_PACKAGE ""libiptcdata""",
    "#endif"
)
Set-Content "$s\config.h" $cfg -Encoding ASCII
"#include <stdint.h>" | Set-Content "$s\_stdint.h" -Encoding ASCII

$obj = Join-Path $blddir "libiptcdata-obj"
if (Test-Path $obj) { Remove-Item $obj -Recurse -Force }
New-Item -ItemType Directory -Force -Path $obj | Out-Null
# i18n.h only no-ops bindtextdomain() when WIN32 (not _WIN32) is defined, so
# define it explicitly and GETTEXT_PACKAGE is never evaluated.
foreach ($c in Get-ChildItem "$s\*.c") {
    & cl /nologo /c /O2 "/$Runtime" /DHAVE_CONFIG_H /DWIN32 /I"$s" /I"$work" /Fo"$obj\$($c.BaseName).obj" $c.FullName
    if ($LASTEXITCODE -ne 0) { throw "compile failed: $($c.Name)" }
}
$lib = "$Prefix\lib\libiptcdata.lib"
if (Test-Path $lib) { Remove-Item $lib -Force }
& lib /nologo /out:$lib (Get-ChildItem "$obj\*.obj").FullName
if ($LASTEXITCODE -ne 0) { throw "lib failed" }

New-Item -ItemType Directory -Force -Path "$Prefix\include\libiptcdata" | Out-Null
Copy-Item "$s\iptc-data.h", "$s\iptc-dataset.h", "$s\iptc-jpeg.h", "$s\iptc-log.h", "$s\iptc-mem.h", "$s\iptc-tag.h", "$s\iptc-utils.h", "$s\_stdint.h" "$Prefix\include\libiptcdata\" -Force

$pfx = $Prefix -replace '\\', '/'
@"
prefix=$pfx
exec_prefix=`${prefix}
libdir=`${prefix}/lib
includedir=`${prefix}/include

Name: libiptcdata
Description: IPTC metadata manipulation library
Version: 1.0.5
Libs: -L`${libdir} -liptcdata
Cflags: -I`${includedir}
"@ | Set-Content "$Prefix\lib\pkgconfig\libiptcdata.pc" -Encoding ASCII

Write-Host ("libiptcdata.lib: {0} KB" -f [math]::Round((Get-Item $lib).Length / 1KB))
