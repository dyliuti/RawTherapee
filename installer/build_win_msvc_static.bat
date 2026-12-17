@echo off
:: =============================================================================
:: build_win_msvc_static.bat - one entry point for the MSVC /MT merged engine.
::
::   1) msvc_deps\build_deps.ps1        -> installer\msvc-prefix (all .lib, /MT)
::   2) msvc_deps\build_rt_msvc_static.ps1 -> installer\output_win_msvc\libtherapee.lib
::
:: Usage: build_win_msvc_static.bat [--clean] [--install]
:: Requires: VS2022 with VC tools, Python 3 + meson, cmake, ninja on PATH.
:: =============================================================================
setlocal
set "HERE=%~dp0"

powershell -NoProfile -ExecutionPolicy Bypass -File "%HERE%msvc_deps\build_deps.ps1" %*
if errorlevel 1 (
    echo [FAILED] dependency prefix build
    exit /b 1
)

powershell -NoProfile -ExecutionPolicy Bypass -File "%HERE%msvc_deps\build_rt_msvc_static.ps1" %*
if errorlevel 1 (
    echo [FAILED] rawengine static merge
    exit /b 1
)

echo [SUCCESS] installer\output_win_msvc\libtherapee.lib
endlocal
exit /b 0