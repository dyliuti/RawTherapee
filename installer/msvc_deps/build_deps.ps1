# =============================================================================
# Build static archives with the Release DLL CRT (/MD), or -Runtime MT.
#
# Usage:
#   powershell -File build_deps.ps1              # build whatever is missing
#   powershell -File build_deps.ps1 -Only exiv2  # rebuild one
#   powershell -File build_deps.ps1 -List
# =============================================================================
param(
    [ValidateSet('MD','MT')][string]$Runtime = 'MD',
    [string]$Prefix = "",
    [string]$Only  = "",
    [switch]$List,
    [switch]$Force
)
$ErrorActionPreference = "Stop"
$ProgressPreference  = "SilentlyContinue"
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12 -bor [Net.SecurityProtocolType]::Tls13

. (Join-Path $PSScriptRoot "msvc_runtime.ps1")
$dl     = Join-Path $PSScriptRoot "dl"
$prefixFwd = ($Prefix -replace '\\', '/')

# Recipes in build order. kind: cmake | meson | script
# Versions match the Android rt-deps prefix so both platforms stay aligned.
$recipes = @(
    @{ n="zlib";    kind="cmake"; f="zlib-1.3.1.tar.gz";            u="https://github.com/madler/zlib/releases/download/v1.3.1/zlib-1.3.1.tar.gz";                      a="-DZLIB_BUILD_EXAMPLES=OFF;-DZLIB_BUILD_MINIZIP=OFF;-DZLIB_BUILD_SHARED=OFF;-DZLIB_BUILD_STATIC=ON" }
    @{ n="jpeg";    kind="cmake"; f="libjpeg-turbo-3.0.4.tar.gz";   u="https://github.com/libjpeg-turbo/libjpeg-turbo/releases/download/3.0.4/libjpeg-turbo-3.0.4.tar.gz"; a="-DENABLE_SHARED=OFF;-DENABLE_STATIC=ON;-DWITH_TURBOJPEG=ON;-DWITH_JPEG8=ON;-DWITH_SIMD=OFF" }
    @{ n="png";     kind="cmake"; f="libpng-1.6.44.tar.gz";         u="https://github.com/pnggroup/libpng/archive/refs/tags/v1.6.44.tar.gz";                    a="-DPNG_SHARED=OFF;-DPNG_STATIC=ON;-DPNG_TESTS=OFF;-DPNG_TOOLS=OFF;-DPNG_FRAMEWORK=OFF" }
    @{ n="tiff";    kind="cmake"; f="tiff-4.7.0.tar.gz";             u="https://download.osgeo.org/libtiff/tiff-4.7.0.tar.gz";                                  a="-Dtiff-tools=OFF;-Dtiff-tests=OFF;-Dtiff-docs=OFF;-Dtiff-contrib=OFF;-Dlzma=OFF;-Dzstd=OFF;-Dwebp=OFF;-Dlerc=OFF;-Djpeg=OFF;-DCMAKE_POLICY_DEFAULT_CMP0091=NEW" }
    @{ n="expat";   kind="cmake"; f="expat-2.6.4.tar.gz";            u="https://github.com/libexpat/libexpat/releases/download/R_2_6_4/expat-2.6.4.tar.gz";        a="-DEXPAT_SHARED_LIBS=OFF;-DEXPAT_BUILD_TESTS=OFF;-DEXPAT_BUILD_EXAMPLES=OFF;-DEXPAT_BUILD_TOOLS=OFF;-DEXPAT_BUILD_DOCS=OFF" }
    @{ n="fftw3f";  kind="cmake"; f="fftw-3.3.10.tar.gz";            u="https://www.fftw.org/fftw-3.3.10.tar.gz";                                             a="-DENABLE_FLOAT=ON;-DENABLE_SSE2=ON;-DENABLE_THREADS=ON;-DWITH_COMBINED_THREADS=ON;-DBUILD_TESTS=OFF" }
    @{ n="lcms2";   kind="meson";  f="lcms2-2.16.tar.gz";             u="https://github.com/mm2/Little-CMS/archive/refs/tags/lcms2.16.tar.gz";                 a="" }
    @{ n="libsigcpp"; kind="meson"; f="libsigc++-2.12.1.tar.xz";     u="https://github.com/libsigcplusplus/libsigcplusplus/releases/download/2.12.1/libsigc++-2.12.1.tar.xz"; a="-Dbuild-examples=false;-Dbuild-tests=false" }
    # libffi 3.4.x has no working MSVC x86_64 port (ffi64.c never dispatches to
    # the win64 entry points win64.S provides), so glib is patched to treat it as
    # optional; only generic marshalling/closure calls are lost, which RT never uses.
    @{ n="libffi";  kind="skip"; f="libffi-3.4.7.tar.gz";           u=""; a="" }
    @{ n="glib";    kind="meson"; f="glib-2.80.5.tar.xz";            u="https://download.gnome.org/sources/glib/2.80/glib-2.80.5.tar.xz";                      a="-Dnls=disabled;-Dtests=false;-Dglib_debug=disabled;-Dlibmount=disabled;-Dselinux=disabled;-Dxattr=false;-Dman-pages=disabled;-Ddtrace=false;-Dsysprof=disabled;-Dintrospection=disabled;-Dglib_assert=false;-Dc_args=-DHAVE_LIBFFI=0" }
    # GLIBMM_STATIC_LIB must be project-wide: the extra_defs_gen tools otherwise
    # compile with dllimport and fail to link against the static lib.
    @{ n="glibmm";  kind="meson"; f="glibmm-2.66.7.tar.xz";          u="https://download.gnome.org/sources/glibmm/2.66/glibmm-2.66.7.tar.xz";                    a="-Dbuild-documentation=false;-Dbuild-examples=false;-Dcpp_args=-DGLIBMM_STATIC_LIB -DGIOMM_STATIC_LIB" }
    @{ n="pixman";  kind="meson"; f="pixman-0.44.0.tar.gz";          u="https://www.cairographics.org/releases/pixman-0.44.0.tar.gz";                           a="-Dtests=disabled;-Dmmx=disabled;-Dsse2=disabled" }
    @{ n="cairo";   kind="meson"; f="cairo-1.18.2.tar.xz";           u="https://cairographics.org/releases/cairo-1.18.2.tar.xz";                                a="-Dtests=disabled;-Dsymbol-lookup=disabled;-Dfontconfig=disabled;-Dfreetype=disabled" }
    @{ n="cairomm"; kind="meson"; f="cairomm-1.14.6.tar.xz";        u="https://www.cairographics.org/releases/cairomm-1.14.6.tar.xz";                          a="-Dbuild-examples=false;-Dcpp_args=-DGLIBMM_STATIC_LIB" }
    @{ n="exiv2";   kind="cmake"; f="exiv2-0.28.5.tar.gz";           u="https://github.com/Exiv2/exiv2/archive/refs/tags/v0.28.5.tar.gz";          a="-DEXIV2_BUILD_SAMPLES=OFF;-DEXIV2_BUILD_EXAMPLES=OFF;-DEXIV2_BUILD_UNIT_TESTS=OFF;-DEXIV2_BUILD_DOC=OFF;-DEXIV2_BUILD_VIDEO=OFF;-DEXIV2_ENABLE_XMP=OFF;-DEXIV2_ENABLE_CURL=OFF;-DEXIV2_ENABLE_BROTLI=OFF;-DEXIV2_ENABLE_INIH=OFF;-DEXIV2_BUILD_SHARED_LIBS=OFF;-DEXIV2_ENABLE_DYNAMIC_RUNTIME=$md" }
    @{ n="lensfun"; kind="script"; f="lensfun-0.3.4.tar.gz"; u="https://github.com/lensfun/lensfun/archive/refs/tags/v0.3.4.tar.gz" }
    @{ n="libraw"; kind="script" }
    # autotools-only: compiled directly with cl/lib by build_iptcdata_msvc.ps1
    @{ n="libiptcdata"; kind="script"; f=""; u=""; a="" }
)

if ($List) { $recipes | ForEach-Object { "{0,-10} {1}" -f $_.n, $_.kind }; return }
if ($Only -and $Only -notin $recipes.n) { throw "Unknown recipe: $Only" }
New-Item -ItemType Directory -Force -Path $dl, $srcdir, $blddir, "$Prefix\lib\pkgconfig" | Out-Null

. (Join-Path $PSScriptRoot "msvc_env.ps1")

# Pin the compiler: a stray CC/CXX (MSYS2 sets CC=gcc in some shells) would make
# meson build MinGW .a/.so instead of MSVC archives.
$env:CC  = "cl"
$env:CXX = "cl"

# meson calls pkg-config by name for glibmm/cairomm. Point PKG_CONFIG at the
# MSYS2 binary but do NOT put mingw64\bin on PATH: that would make CMake pick
# MinGW gcc and meson pick the MSYS2 python (which has no mesonbuild).
$pkgconf = "C:\pack\app\code\msys2\mingw64\bin\pkg-config.exe"
$py      = "C:\Users\ymw\AppData\Local\Programs\Python\Python311\python.exe"
$env:PKG_CONFIG        = $pkgconf
$env:PKG_CONFIG_LIBDIR = "$Prefix\lib\pkgconfig"
$env:PKG_CONFIG_PATH   = "$Prefix\lib\pkgconfig"

# Drop a build dir even when a previous meson run left a handle on its log.
function Clear-Dir($p) {
    if (-not (Test-Path $p)) { return }
    for ($i = 1; $i -le 5; $i++) {
        try { Remove-Item $p -Recurse -Force -ErrorAction Stop; return }
        catch { Start-Sleep -Seconds 2 }
    }
    & cmd /c "rmdir /s /q `"$p`"" 2>$null | Out-Null
}

function Get-Src($name, $url, $outfile) {
    $arc = Join-Path $dl $outfile
    if (-not (Test-Path $arc)) {
        Write-Host "[$name] downloading $url"
        Invoke-WebRequest -Uri $url -OutFile $arc -UseBasicParsing -TimeoutSec 600
    }
    $dest = Join-Path $srcdir $name
    if (-not (Test-Path (Join-Path $dest "CMakeLists.txt")) -and
        -not (Test-Path (Join-Path $dest "meson.build"))) {
        New-Item -ItemType Directory -Force -Path $dest | Out-Null
        Write-Host "[$name] extracting"
        tar -xf $arc -C $dest --strip-components=1
        if ($LASTEXITCODE) { throw "[$name] extraction failed" }
        if ($md -and $name -eq 'glib') {
            # Ignore old build files and patched top-level sources; reuse wrap sources only.
            foreach ($sub in @('packagecache','gvdb','proxy-libintl')) {
                $cache = "$PSScriptRoot\src\glib\subprojects\$sub"
                if (Test-Path $cache) { Copy-Item $cache "$dest\subprojects" -Recurse -Force }
            }
        }
    }
    return $dest
}

function Fix-PcFiles {
    Get-ChildItem "$Prefix\lib\pkgconfig\*.pc" -ErrorAction SilentlyContinue | ForEach-Object {
        $c = Get-Content $_.FullName -Raw -Encoding UTF8
        # These come from the autotools templates but have no counterpart in a
        # static MSVC build: libintl (nls disabled) and the POSIX -lm/-ldl/
        # -lpthread shims. The named ones are unambiguous; the bare -l needs a
        # whole-token match so -lglib-2.0 survives.
        foreach ($bad in @('-lintl', '-ldl', '-lm', '-lpthread', '-pthread', '-lrt')) {
            $c = $c -replace [regex]::Escape($bad), ''
        }
        $c = $c -replace "(?<!\S)-l(?=\s|$)", ''
        Set-Content $_.FullName -Value $c -NoNewline -Encoding ASCII
    }
}

# meson names static archives libfoo.a even under MSVC, but pkg-config emits
# -lfoo and CMake turns that into foo.lib, which then does not exist. Mirror
# every lib*.a into <name>.lib with lib.exe so both spellings resolve.
function Normalize-Archives {
    # Stale artifacts that no recipe produces any more: the abandoned MinGW/gcc
    # attempt, plus libpng16.a (1.6.43, /MD) and libz.a (1.2.11). Their mirrors
    # png16.lib / z.lib are what cairo.pc's -lpng16 -lz resolve to, so they
    # shadowed the /MT CMake builds of libpng and zlib.
    foreach ($stale in @("libgirepository-2.0.a", "libpng16.a", "libz.a")) {
        $p = Join-Path "$Prefix\lib" $stale
        if (Test-Path $p) { Remove-Item $p -Force }
    }
    foreach ($a in Get-ChildItem "$Prefix\lib\lib*.a" -ErrorAction SilentlyContinue) {
        $name = $a.BaseName -replace '^lib', ''
        $lib = Join-Path $a.DirectoryName "$name.lib"
        # Re-mirror when the .a is newer: the .lib may be a stale DLL import
        # library (glibmm ships glibmm-vc143-2.4.lib next to libglibmm-...a),
        # and merging an import lib leaves every symbol as __imp_*.
        if ((Test-Path $lib) -and (Get-Item $lib).LastWriteTime -ge $a.LastWriteTime) { continue }
        & lib /nologo "/out:$lib" $a.FullName
        if ($LASTEXITCODE -ne 0) { throw "could not mirror $($a.Name) to $name.lib" }
    }
    # CMake installs these under names pkg-config does not ask for (cairo.pc wants
    # -lpng16 -lz, expat.pc -lexpat), so keep a copy under the requested name.
    # Always recopy: an alias left over from an older mirror can be newer than the
    # real archive yet carry the wrong CRT.
    $aliases = @(
        @("libpng16_static.lib", "png16.lib"),
        @("zlibstatic.lib",      "z.lib"),
        @("libexpatMD.lib",      "expat.lib")
    )
    foreach ($al in $aliases) {
        $src = Join-Path "$Prefix\lib" $al[0]
        $dst = Join-Path "$Prefix\lib" $al[1]
        if (-not (Test-Path $src)) { continue }
        Copy-Item $src $dst -Force
        Write-Host "alias $($al[1]) <- $($al[0])"
    }
}

function Expand-Args($r) {
    # @PREFIX@ lets a recipe reference the install prefix inside its -D args.
    ($r.a -split ';' | Where-Object { $_ }) | ForEach-Object { $_ -replace '@PREFIX@', ($Prefix -replace '\\', '/') }
}

function Build-CMakeDep($r) {
    $s = Get-Src $r.n $r.u $r.f
    $b = Join-Path $blddir $r.n
    Clear-Dir $b
    Write-Host "=== [$($r.n)] cmake configure (/$Runtime) ==="
    $args = @(
        "-S", $s, "-B", $b, "-G", "Ninja",
        "-DCMAKE_BUILD_TYPE=Release",
        "-DCMAKE_INSTALL_PREFIX=$Prefix",
        "-DCMAKE_PREFIX_PATH=$Prefix",
        "-DCMAKE_MSVC_RUNTIME_LIBRARY=$cmakeRuntime",
        # CMAKE_MSVC_RUNTIME_LIBRARY is ignored unless CMP0091 is NEW, and projects
        # declaring cmake_minimum_required < 3.15 (fftw 3.0, libpng, expat) default
        # it to OLD and silently compile /MD.
        "-DCMAKE_POLICY_DEFAULT_CMP0091=NEW",
        "-DBUILD_SHARED_LIBS=OFF"
    ) + (Expand-Args $r)
    if ($r.n -eq 'jpeg') { $args += "-DWITH_CRT_DLL=$md" }
    if ($r.n -in @('png','tiff','exiv2')) {
        $args += "-DZLIB_LIBRARY_RELEASE=$prefixFwd/lib/zlibstatic.lib"
        $args += "-DZLIB_INCLUDE_DIR=$prefixFwd/include"
    }
    & cmake @args
    if ($LASTEXITCODE -ne 0) { throw "[$($r.n)] configure failed" }
    & cmake --build $b --parallel
    if ($LASTEXITCODE -ne 0) { throw "[$($r.n)] build failed" }
    & cmake --install $b
    if ($LASTEXITCODE -ne 0) { throw "[$($r.n)] install failed" }
    # Windows CMake installs omit these .pc files. Without them GLib falls
    # back to zlib-1.2.11 and overwrites both freshly installed zlib headers.
    if ($r.n -in @('zlib','png')) {
        $pkg = if ($r.n -eq 'zlib') { 'zlib' } else { 'libpng' }
        $ver = if ($r.n -eq 'zlib') { '1.3.1' } else { '1.6.44' }
        $libs = if ($r.n -eq 'zlib') { '-lz' } else { '-lpng16 -lz' }
        @(
            "prefix=$prefixFwd", 'libdir=${prefix}/lib', 'includedir=${prefix}/include',
            "Name: $pkg", "Description: $pkg static", "Version: $ver",
            ('Libs: -L${libdir} ' + $libs), 'Cflags: -I${includedir}'
        ) | Set-Content "$Prefix\lib\pkgconfig\$pkg.pc" -Encoding ASCII
    }
}
# A few upstream releases hard-block configurations we need. Patch after extract.
# meson rejects a UTF-8 BOM, so always write through WriteAllText with no BOM.
function Write-NoBom($p, $c) {
    # $c may be an array of lines; WriteAllText would stringify it as one line.
    if ($c -isnot [string]) { $c = ($c -join "`n") }
    [IO.File]::WriteAllText($p, $c, (New-Object Text.UTF8Encoding($false)))
}

function Patch-Src($name, $s) {
    if ($name -eq "glibmm") {
        # glib/meson.build errors out on static+MSVC. giommconfig.h honours
        # GIOMM_STATIC_LIB, but glibmmconfig.h defines GLIBMM_DLL for every
        # _MSC_VER build, so GLIBMM_API stays dllimport in every consumer (RT,
        # giomm) and each Glib:: call is left as __imp_*. Gate it on the macro.
        $cfg = Join-Path $s "glib\glibmmconfig.h.meson"
        if (Test-Path $cfg) {
            $cc = Get-Content $cfg -Raw -Encoding UTF8
            $cc = $cc -replace "(?m)^#  define GLIBMM_DLL 1\r?$",
                "#  if !defined(GLIBMM_STATIC_LIB)`n#   define GLIBMM_DLL 1`n#  endif"
            Write-NoBom $cfg $cc
            Write-Host "[glibmm] patched glibmmconfig.h.meson: GLIBMM_DLL gated on GLIBMM_STATIC_LIB"
        }
        $f = Join-Path $s "glib\meson.build"
        if (Test-Path $f) {
            $c = Get-Content $f -Raw -Encoding UTF8
            $c = $c -replace "(?m)^(\s*)error\('Static builds are not supported by MSVC-style builds'\)", '$1# patched: static MSVC build allowed'
            Write-NoBom $f $c
            Write-Host "[glibmm] patched meson static gate"
        }
        # tools/extra_defs_gen and tests link with dllimport against the static
        # libs (upstream's stated reason for blocking static MSVC). RT only needs
        # the libraries. subdir('tools') also defines install_procdir, used later.
        $m = Join-Path $s "meson.build"
        $mc = Get-Content $m -Raw -Encoding UTF8
        $mc = $mc -replace "(?m)^(\s*)subdir\('tools'\)", '$1install_procdir = ''''  # patched: tools dropped'
        $mc = $mc -replace "(?m)^(\s*)subdir\('tests'\)", '$1# patched: dllimport vs static'
        # cpp_args only reaches the targets that declare it; giomm's own targets in
        # gio/giomm/meson.build kept dllimport and left every Glib::Variant call as
        # __imp_*. Make both macros project-wide. Anchor on the *whole* project()
        # call (it spans several lines) and insert after its closing paren.
        if (-not $mc.Contains('patched: project-wide static')) {
            $mc = [regex]::Replace($mc, '(?ms)^project\((.*?)^\)\s*$',
                ('$0' + "`r`n" + "add_project_arguments('-DGLIBMM_STATIC_LIB', '-DGIOMM_STATIC_LIB', language : 'cpp')  # patched: project-wide static"), 1)
        }
        Write-NoBom $m $mc
        Write-Host "[glibmm] patched meson.build: tools/tests dropped"
        # giomm's own targets only pass -DGIOMM_BUILD=1 (gio/giomm/meson.build:216),
        # so GIOMM_API stayed dllimport inside libgiomm and every Glib::Variant call
        # was left as __imp_*. Both library() branches share giomm_cpp_flags.
        $gf = Join-Path $s "gio\giomm\meson.build"
        if (Test-Path $gf) {
            $gc = Get-Content $gf -Raw -Encoding UTF8
            if ($gc.Contains("giomm_cpp_flags = [ '-DGIOMM_BUILD=1' ]")) {
                $gc = $gc.Replace("giomm_cpp_flags = [ '-DGIOMM_BUILD=1' ]",
                    "giomm_cpp_flags = [ '-DGIOMM_BUILD=1', '-DGIOMM_STATIC_LIB', '-DGLIBMM_STATIC_LIB' ]  # patched: static")
                Write-NoBom $gf $gc
                Write-Host "[glibmm] patched giomm_cpp_flags (static)"
            }
        }
    }
    if ($name -eq "glib") {
        # In a static archive, a C++ global constructor in another object can
        # call g_utf8_collate before GLib's CRT constructor has initialized the
        # Win32 GPrivate lock. Make that lock safe on first use, independent of
        # archive extraction and .CRT$XCU ordering.
        $tw = Join-Path $s "glib\gthread-win32.c"
        $tc = Get-Content $tw -Raw -Encoding UTF8
        if ($tc -notmatch "g_private_lock_ensure_initialized") {
            $lockDecl = "static CRITICAL_SECTION g_private_lock;"
            if (-not $tc.Contains($lockDecl)) { throw "[glib] cannot locate g_private_lock declaration" }
            $lockInit = @"
static CRITICAL_SECTION g_private_lock;
static INIT_ONCE g_private_lock_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK
g_private_lock_init_once (PINIT_ONCE once,
                          PVOID     parameter,
                          PVOID    *context)
{
  (void) once;
  (void) parameter;
  (void) context;
  InitializeCriticalSection (&g_private_lock);
  return TRUE;
}

static void
g_private_lock_ensure_initialized (void)
{
  if (!InitOnceExecuteOnce (&g_private_lock_once,
                            g_private_lock_init_once,
                            NULL,
                            NULL))
    g_thread_abort ((gint) GetLastError (), "InitOnceExecuteOnce");
}
"@
            # Replace the original init BEFORE inserting the callback, or it
            # calls ensure recursively while InitOnceExecuteOnce holds the lock.
            $enterLock = "      EnterCriticalSection (&g_private_lock);"
            if (-not $tc.Contains($enterLock)) { throw "[glib] cannot locate GPrivate lock use" }
            $tc = $tc.Replace($enterLock, "      /* Static archive constructors may reach GLib before its CRT constructor. */`r`n      g_private_lock_ensure_initialized ();`r`n$enterLock")
            $initLock = "  InitializeCriticalSection (&g_private_lock);"
            if (-not $tc.Contains($initLock)) { throw "[glib] cannot locate GPrivate lock initialization" }
            $tc = $tc.Replace($initLock, "  g_private_lock_ensure_initialized ();")
            $tc = $tc.Replace($lockDecl, $lockInit.TrimEnd())
            Write-Host "[glib] patched lazy GPrivate lock initialization for static archive startup"
        }
        # Repair sources patched by the old script, too.
        $tc = $tc -replace '(?s)(g_private_lock_init_once \(PINIT_ONCE [^}]*?)g_private_lock_ensure_initialized \(\);', '$1InitializeCriticalSection (&g_private_lock);'
        if ($tc -notmatch '(?s)g_private_lock_init_once \(PINIT_ONCE [^}]*InitializeCriticalSection \(&g_private_lock\);') {
            throw '[glib] invalid GPrivate once callback'
        }
        Write-NoBom $tw $tc

        # libffi 3.4.x cannot be built for x86_64 with MSVC (its win64.S is
        # AT&T-only and ffi64.c references enum values that X86_WIN64 omits).
        # gobject only needs libffi for g_cclosure_marshal_generic{,_va}, which
        # neither RT nor glibmm call, so make it optional and stub those two.
        $f = Join-Path $s "meson.build"
        $c = Get-Content $f -Raw -Encoding UTF8
        $c = $c -replace "dependency\('libffi', version : '>= 3\.0\.0'\)", "dependency('libffi', version : '>= 3.0.0', required : false)"
        Write-NoBom $f $c

        $g = Join-Path $s "gobject\gclosure.c"
        if (Select-String -Path $g -SimpleMatch 'libffi unavailable: generic marshalling' -Quiet) { return }
        $lines = Get-Content $g -Encoding UTF8
        # The ffi-dependent block starts at the LAST '#include <ffi.h>' and
        # runs to EOF (g_cclosure_marshal_generic{,_va} and their helpers).
        $idx = -1
        for ($i = 1; $i -lt $lines.Count; $i++) { if ($lines[$i] -match '^#include <ffi\.h>') { $idx = $i } }
        if ($idx -lt 0) { throw "[glib] cannot locate ffi block in gclosure.c" }
        $head = $lines[0..($idx - 1)] + "#if HAVE_LIBFFI"
        # The early '#include <ffi.h>' (line ~30) is only needed by the block.
        $guarded = @()
        foreach ($l in $head) {
            if ($l -eq '#include <ffi.h>') {
                $guarded += "#if HAVE_LIBFFI", "#include <ffi.h>", "#endif"
            } else {
                $guarded += $l
            }
        }
        $head = $guarded
        $tail = @(
            "#else",
            "/* libffi unavailable: generic marshalling is unsupported. GLib itself",
            "   never calls these; RT and glibmm use type-specific marshallers. */",
            "void",
            "g_cclosure_marshal_generic (GClosure     *closure,",
            "                            gpointer      return_value,",
            "                            guint         n_param_values,",
            "                            const GValue *param_values,",
            "                            gpointer      invocation_hint,",
            "                            gpointer      marshal_data)",
            "{",
            "  (void) closure; (void) return_value; (void) n_param_values;",
            "  (void) param_values; (void) invocation_hint; (void) marshal_data;",
            "  g_critical (""g_cclosure_marshal_generic: libffi support unavailable"");",
            "}",
            "void",
            "g_cclosure_marshal_generic_va (GClosure *closure,",
            "                               gpointer   return_value,",
            "                               gpointer   instance,",
            "                               va_list    args,",
            "                               gpointer   marshal_data,",
            "                               int        n_params,",
            "                               GType     *param_types)",
            "{",
            "  (void) closure; (void) return_value; (void) instance; (void) args;",
            "  (void) marshal_data; (void) n_params; (void) param_types;",
            "  g_critical (""g_cclosure_marshal_generic_va: libffi support unavailable"");",
            "}",
            "#endif"
        )
        Write-NoBom $g ($head + $lines[$idx..($lines.Count - 1)] + $tail)
        Write-Host "[glib] patched gclosure.c ffi block + optional libffi"

        # girepository is only useful with libffi (girffi.h/function-info.c/
        # ginvoke.c are all ffi-typed), so drop the whole subdir instead of
        # stubbing it. RT resolves glib/gobject/gio/gmodule/gthread only.
        $m = Join-Path $s "meson.build"
        $mc = Get-Content $m -Raw -Encoding UTF8
        $mc = $mc -replace "(?m)^(\s*)subdir\('girepository'\)", '$1# patched: needs libffi (see Patch-Src glib)'
        Write-NoBom $m $mc
        Write-Host "[glib] patched meson.build: girepository dropped"

    }
}

function Build-MesonDep($r) {
    $s = Get-Src $r.n $r.u $r.f
    Patch-Src $r.n $s
    $b = Join-Path $blddir $r.n
    Clear-Dir $b
    Write-Host "=== [$($r.n)] meson setup (static + /$Runtime) ==="
    $args = @(
        "setup", $b, $s,
        "--prefix", $prefixFwd,
        "--buildtype", "release",
        "--default-library", "static",
        "-Db_vscrt=$($Runtime.ToLowerInvariant())",
        "--wrap-mode", "nodownload"
    ) + (Expand-Args $r)
    if ($r.n -eq 'glib') { $args += '--force-fallback-for=pcre2' }
    & $py -m mesonbuild.mesonmain @args
    if ($LASTEXITCODE -ne 0) { throw "[$($r.n)] meson setup failed" }
    & $py -m mesonbuild.mesonmain compile -C $b
    if ($LASTEXITCODE -ne 0) { throw "[$($r.n)] meson compile failed" }
    & $py -m mesonbuild.mesonmain install -C $b
    if ($LASTEXITCODE -ne 0) { throw "[$($r.n)] meson install failed" }
}

# Never infer completion from a substring (e.g. glibmm is not glib).
# A removed prefix or failed forced rebuild must invalidate the cache.
$archiveNames = @{
    zlib='zlibstatic'; jpeg='jpeg-static'; png='libpng16_static'; expat='libexpatMD'
    libsigcpp='sigc-2.0'; glib='glib-2.0'; glibmm='glibmm-vc143-2.4'
    pixman='pixman-1'; cairomm='cairomm-vc143-1.0'; libraw='libraw_r'
}
$results = @{}
foreach ($r in $recipes) {
    if ($Only -and $r.n -ne $Only) { continue }
    $marker = Join-Path $blddir "$($r.n).installed"
    $archive = $archiveNames[$r.n]
    if (-not $archive) { $archive = $r.n }
    $installed = Test-Path "$Prefix\lib\$archive.lib"
    if (-not $Force -and $installed -and ((-not $md) -or ((Test-Path $marker) -and (Get-Content $marker) -eq $Prefix))) {
        Write-Host "=== [$($r.n)] already installed, skipped ==="
        $results[$r.n] = "SKIP"
        continue
    }
    try {
        if ($r.kind -eq "skip") {
            Write-Host "=== [$($r.n)] skipped (see Patch-Src glib) ==="
            $results[$r.n] = "SKIP"
            continue
        }
        Set-Content $marker 'incomplete'
        if ($r.kind -eq "script") {
            if ($r.f) { Get-Src $r.n $r.u $r.f | Out-Null }
            $script = if ($r.n -eq 'libiptcdata') { 'build_iptcdata_msvc.ps1' } else { "build_$($r.n)_msvc.ps1" }
            & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot $script) -Runtime $Runtime -Prefix $Prefix
            if ($LASTEXITCODE -ne 0) { throw "[$($r.n)] script failed" }
        } elseif ($r.kind -eq "meson") { Build-MesonDep $r } else { Build-CMakeDep $r }
        Fix-PcFiles
        Normalize-Archives
        if (-not (Test-Path "$Prefix\lib\$archive.lib")) { throw "Expected $archive.lib not installed" }
        if ($md -and $r.n -eq 'glib' -and -not (Select-String -Path "$Prefix\include\zlib.h" -SimpleMatch '#define ZLIB_VERSION "1.3.1"' -Quiet)) {
            throw 'GLib replaced the shared zlib headers; rebuild zlib first'
        }
        Set-Content $marker $Prefix
        $results[$r.n] = "OK"
    } catch {
        $results[$r.n] = "FAIL: $_"
        Write-Host $_
    }
}

Fix-PcFiles
Normalize-Archives
# expat's CMake install does not emit a .pc, but RT requires expat via pkg-config.
if (-not (Test-Path "$Prefix\lib\pkgconfig\expat.pc")) {
    $pfx = $Prefix -replace '\\', '/'
    @(
        "prefix=$pfx",
        "exec_prefix=`${prefix}",
        "libdir=`${prefix}/lib",
        "includedir=`${prefix}/include",
        "",
        "Name: expat",
        "Description: Expat XML parser",
        "Version: 2.6.4",
        "Libs: -L`${libdir} -lexpat",
        "Cflags: -I`${includedir}"
    ) | Set-Content "$Prefix\lib\pkgconfig\expat.pc" -Encoding ASCII
    Write-Host "wrote expat.pc"
}

Write-Host "========== SUMMARY =========="
foreach ($k in $recipes.n) { Write-Host ("{0,-10} {1}" -f $k, $results[$k]) }
$failed = $results.Values | Where-Object { $_ -like "FAIL*" }
Write-Host "prefix: $Prefix"
if ($failed) { exit 1 }
