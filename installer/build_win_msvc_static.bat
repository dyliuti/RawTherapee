@echo off
:: =============================================================================
:: MSVC Release static engine, /MD by default. --mt selects the legacy tree.
:: Usage: build_win_msvc_static.bat [--md|--mt] [--force] [--clean] [--install]
:: Requires: VS2022 with VC tools, Python 3 + meson, cmake, ninja on PATH.
:: =============================================================================
setlocal
set "HERE=%~dp0"
set "CRT=MD"
set "DEPS="
set "ENGINE="
:args
if "%~1"=="" goto build
if /i "%~1"=="--md" (set "CRT=MD") else if /i "%~1"=="--mt" (set "CRT=MT") else if /i "%~1"=="--force" (
    set "DEPS=-Force"
) else if /i "%~1"=="--install" (
    set "ENGINE=%ENGINE% -Install"
) else if /i "%~1"=="--clean" (
    set "ENGINE=%ENGINE% -Clean"
) else (
    echo Unknown argument: %~1
    exit /b 2
)
shift
goto args

:build
powershell -NoProfile -ExecutionPolicy Bypass -File "%HERE%msvc_deps\build_deps.ps1" -Runtime %CRT% %DEPS%
if errorlevel 1 (
    echo [FAILED] dependency prefix build
    exit /b 1
)

powershell -NoProfile -ExecutionPolicy Bypass -File "%HERE%msvc_deps\build_rt_msvc_static.ps1" -Runtime %CRT% %ENGINE%
if errorlevel 1 (
    echo [FAILED] rawengine static merge
    exit /b 1
)

echo [SUCCESS] Release /%CRT% libtherapee.lib
endlocal
exit /b 0
