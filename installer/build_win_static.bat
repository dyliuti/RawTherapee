@echo off
:: =============================================================================
:: build_win_static.bat — 在 Windows 上启动 MSYS2 ucrt64 环境并执行
::                      build_win_static.sh，产出单体静态库 libtherapee.a
::
:: 用法:
::   build_win_static.bat [--jobs N] [--clean]
::
:: 前提: 已安装 MSYS2 (默认 C:\pack\app\code\msys2)，ucrt64 工具链与
::       mingw-w64-ucrt-x86_64-{cmake,ninja,pkgconf} 及 RT 依赖的静态库已装。
::
:: 注意: 产物是 MinGW 目标码(动态 CRT，/MD 等价)，不能链进 /MT 模块。
::       真正的 /MT 需要 MSVC 重编 RT 及其全部三方依赖，见 build_win_static.sh 头部。
:: =============================================================================

setlocal EnableExtensions DisableDelayedExpansion

set "MSYS2_ROOT=C:\pack\app\code\msys2"
if not exist "%MSYS2_ROOT%\usr\bin\bash.exe" (
    echo [ERROR] MSYS2 not found at %MSYS2_ROOT%
    exit /b 1
)

set "SCRIPT_DIR=%~dp0"
if "%SCRIPT_DIR:~-1%"=="\" set SCRIPT_DIR=%SCRIPT_DIR:~0,-1%

:: Windows 路径 -> MSYS2 路径
set MSYS_SCRIPT_DIR=%SCRIPT_DIR:\=%
set DRIVE=%MSYS_SCRIPT_DIR:~0,1%
for %%i in (a b c d e f g h i j k l m n o p q r s t u v w x y z) do (
    if /I "%DRIVE%"=="%%i" set DRIVE=%%i
)
set MSYS_SCRIPT_DIR=/%DRIVE%/%MSYS_SCRIPT_DIR:~3%

echo Starting static build via MSYS2 ucrt64 ...
echo Script: %SCRIPT_DIR%\build_win_static.sh
echo.

"%MSYS2_ROOT%\usr\bin\bash.exe" -l -c ^
    "export PATH=/ucrt64/bin:/usr/bin:$PATH; exec bash '%MSYS_SCRIPT_DIR%/build_win_static.sh' %*"
set "BUILD_EXIT=%ERRORLEVEL%"

if not "%BUILD_EXIT%"=="0" (
    echo.
    echo [FAILED] static build returned error %BUILD_EXIT%
    endlocal
    exit /b %BUILD_EXIT%
)

echo.
echo [SUCCESS] Output is at: %SCRIPT_DIR%\output_win_static\
endlocal
exit /b 0