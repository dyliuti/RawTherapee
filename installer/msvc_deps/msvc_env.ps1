# 在当前 PowerShell 会话里加载 VS2022 x64 编译环境（vcvars64.bat）。
# 用法: . .\msvc_env.ps1  然后 $env:LIB/$env:INCLUDE/$env:PATH 即指向 MSVC /MT 工具链。
$ErrorActionPreference = "Stop"

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $vswhere)) { throw "vswhere not found: $vswhere" }

$vs = & $vswhere -latest -products * `
    -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 `
    -property installationPath
if (-not $vs) { throw "no VS with VC tools found" }
Write-Host "VS: $vs"

$vcvars = Join-Path $vs "VC\Auxiliary\Build\vcvars64.bat"
if (-not (Test-Path $vcvars)) { throw "vcvars64 not found: $vcvars" }

# vcvars64 only mutates the cmd environment, so dump it from a temporary batch
# file and replay every variable into this session. (Calling vcvars through
# `cmd /c "... && set"` loses the output because of the leading quote.)
$tmp = Join-Path $env:TEMP ("rt_vcvars_env_{0}.bat" -f [guid]::NewGuid().ToString("N"))
@"
@echo off
call "$vcvars" >nul 2>&1
set
"@ | Set-Content $tmp -Encoding ASCII
try {
    $lines = & cmd /c $tmp
} finally {
    Remove-Item $tmp -Force -ErrorAction SilentlyContinue
}
foreach ($l in $lines) {
    if ($l -match '^([^=]+)=(.*)$') {
        Set-Item -Path "Env:$($matches[1])" -Value $matches[2]
    }
}
if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
    throw "MSVC env not loaded (cl.exe not on PATH); vcvars64: $vcvars"
}
Write-Host ("MSVC env loaded; cl = " + (Get-Command cl.exe).Source)