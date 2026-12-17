# libffi 3.4.7 has no meson/CMake build and its MSVC path (msvcc.sh + ml64)
# cannot assemble the AT&T-syntax src/x86/win64.S. VS2022 ships clang, whose
# integrated assembler does, so build libffi with clang-cl (/MT) + clang for .S.
#
# Output: <prefix>/lib/libffi.lib + include/{ffi.h,ffitarget.h,ffi_common.h} + .pc
$ErrorActionPreference = "Stop"

$installer = Split-Path $PSScriptRoot -Parent
$Prefix = Join-Path $installer "msvc-prefix"
if ($env:RT_MSVS_PREFIX) { $Prefix = $env:RT_MSVS_PREFIX }
New-Item -ItemType Directory -Force -Path "$Prefix\lib\pkgconfig", "$Prefix\include" | Out-Null

. (Join-Path $PSScriptRoot "msvc_env.ps1")

$llvm = "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Tools\Llvm\x64\bin"
$clangcl = "$llvm\clang-cl.exe"
$clang   = "$llvm\clang.exe"
if (-not (Test-Path $clangcl)) { throw "clang-cl not found: $clangcl" }

$arc = Join-Path $PSScriptRoot "dl\libffi-3.4.7.tar.gz"
if (-not (Test-Path $arc)) { throw "libffi-3.4.7.tar.gz missing: $arc" }
$w = Join-Path $PSScriptRoot "src\libffi"
if (-not (Test-Path "$w\src\x86\ffi64.c")) {
    if (Test-Path $w) { Remove-Item $w -Recurse -Force }
    New-Item -ItemType Directory -Force -Path $w | Out-Null
    tar -xf $arc -C $w --strip-components=1
}

# ffi.h is generated from include/ffi.h.in by configure; do the 4 substitutions.
$ffiH = Get-Content "$w\include\ffi.h.in" -Raw
$ffiH = $ffiH -replace '@VERSION@', '3.4.7' `
               -replace '@TARGET@', 'X86_WIN64' `
               -replace '@HAVE_LONG_DOUBLE@', '1' `
               -replace '@FFI_EXEC_TRAMPOLINE_TABLE@', '0'
Set-Content "$w\ffi.h" $ffiH -Encoding ASCII
# Minimal Win64 fficonfig.h: no POSIX headers, no mmap, long double == double.
$cfg = @(
    "/* fficonfig.h - hand-written for MSVC/clang x86_64 (no configure available). */",
    "#ifndef FFI_CONFIG_H",
    "#define FFI_CONFIG_H",
    "#define X86_WIN64 1",
    "#define SIZEOF_DOUBLE 8",
    "#define SIZEOF_LONG_DOUBLE 8",
    "#define SIZEOF_SIZE_T 8",
    "#define HAVE_LONG_DOUBLE 1",
    "#define HAVE_ALLOCA 1",
    "#define HAVE_MEMCPY 1",
    "#define HAVE_STRING_H 1",
    "#define HAVE_STDLIB_H 1",
    "#define HAVE_STDINT_H 1",
    "#define HAVE_INTTYPES_H 1",
    "#define HAVE_SYS_TYPES_H 1",
    "#define STDC_HEADERS 1",
    "#define PACKAGE ""libffi""",
    "#define PACKAGE_NAME ""libffi""",
    "#define PACKAGE_VERSION ""3.4.7""",
    "#define VERSION ""3.4.7""",
    # ffi_common.h uses object-like FFI_HIDDEN (C), win64.S uses FFI_HIDDEN(name)
    # (asm). LIBFFI_ASM is defined by win64.S before it includes this header.
    "#ifdef LIBFFI_ASM",
    "#define FFI_HIDDEN(name)",
    "#else",
    "#define FFI_HIDDEN",
    "#endif",
    "#endif"
)
Set-Content "$w\fficonfig.h" $cfg -Encoding ASCII

# libffi 3.4.7's src/x86/ffi64.c still references FFI_EFI64/FFI_UNIX64, which
# ffitarget.h only declares in the non-X86_WIN64 enum (upstream ships an MSVC
# build for aarch64 only). For a Windows-only build the intent is unambiguous:
# GNUW64 is the only alternate ABI and the "not unix64" test is always true.
$ffi64 = "$w\src\x86\ffi64.c"
$c = Get-Content $ffi64 -Raw
$c = $c -replace 'cif->abi == FFI_EFI64 \|\| cif->abi == FFI_GNUW64', 'cif->abi == FFI_GNUW64'
$c = $c -replace 'cif->abi != FFI_UNIX64', '1'
Set-Content $ffi64 $c -Encoding ASCII

$obj = Join-Path $PSScriptRoot "build\libffi-obj"
if (Test-Path $obj) { Remove-Item $obj -Recurse -Force }
New-Item -ItemType Directory -Force -Path $obj | Out-Null

$inc = @("-I$w", "-I$w\include", "-I$w\src", "-I$w\src\x86")
$sources = @(
    "src\prep_cif.c", "src\types.c", "src\raw_api.c", "src\java_raw_api.c",
    "src\closures.c", "src\tramp.c", "src\x86\ffi64.c"
)
foreach ($s in $sources) {
    $o = Join-Path $obj ([IO.Path]::GetFileNameWithoutExtension($s) + ".obj")
    # FFI_STATIC_BUILD blanks the dllimport on FFI_EXTERN; without it every
    # ffi_type definition is rejected as "definition of dllimport data".
    & $clangcl /nologo /c /O2 /MT /DFFI_STATIC_BUILD /w @inc /Fo"$o" "$w\$s"
    if ($LASTEXITCODE -ne 0) { throw "compile failed: $s" }
}
# win64.S is AT&T syntax; clang's COFF target defaults to Intel, so wrap it with
# .att_syntax prefix (the integrated assembler then accepts %rcx, $-offsets, ...).
$asmWrap = Join-Path $obj "win64_att.S"
".att_syntax prefix`n#include `"win64.S`"" | Set-Content $asmWrap -Encoding ASCII
$asmObj = Join-Path $obj "win64.obj"
& $clang --target=x86_64-pc-windows-msvc -c -o $asmObj $asmWrap "-I$w\src\x86" @inc
if ($LASTEXITCODE -ne 0) { throw "assemble failed: win64.S" }

$lib = "$Prefix\lib\libffi.lib"
if (Test-Path $lib) { Remove-Item $lib -Force }
& lib /nologo "/out:$lib" (Get-ChildItem "$obj\*.obj").FullName
if ($LASTEXITCODE -ne 0) { throw "lib failed" }

Copy-Item "$w\ffi.h" "$Prefix\include\" -Force
Copy-Item "$w\include\ffi_common.h" "$Prefix\include\" -Force
Copy-Item "$w\src\x86\ffitarget.h" "$Prefix\include\" -Force

$pfx = $Prefix -replace '\\', '/'
@(
    "prefix=$pfx",
    "exec_prefix=`${prefix}",
    "libdir=`${prefix}/lib",
    "includedir=`${prefix}/include",
    "",
    "Name: libffi",
    "Description: Portable foreign function interface library",
    "Version: 3.4.7",
    "Libs: -L`${libdir} -lffi",
    "Cflags: -DFFI_STATIC_BUILD -I`${includedir}"
) | Set-Content "$Prefix\lib\pkgconfig\libffi.pc" -Encoding ASCII

Write-Host ("libffi.lib: {0} KB" -f [math]::Round((Get-Item $lib).Length / 1KB))