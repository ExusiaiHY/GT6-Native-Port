<#
.SYNOPSIS
    One-click Windows x86-64 + NVIDIA Vulkan 1.3 native build for Gran Turismo 6.

.DESCRIPTION
    Auto-imports Visual Studio 64-bit SDK/UCRT environment, locates LLVM clang-cl
    + lld-link and LunarG Vulkan SDK (with glslang HLSL->SPIR-V), configures CMake
    with Ninja, and builds native gt6.exe with AVX2 + SPU musttail + Vulkan 1.3.

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File .\scripts\win_build.ps1
    powershell -ExecutionPolicy Bypass -File .\scripts\win_build.ps1 -Clean
#>
[CmdletBinding()]
param(
    [string]$TreeDir = "",
    [string]$BuildDir = "",
    [ValidateSet("Release", "RelWithDebInfo", "Debug")]
    [string]$BuildType = "Release",
    [int]$Jobs = 0,
    [switch]$Clean,
    [switch]$ConfigureOnly
)

$ErrorActionPreference = "Stop"

$RepoDir = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$RootDir = (Resolve-Path (Join-Path $RepoDir "..")).Path
if (-not $TreeDir)  { $TreeDir  = Join-Path $RootDir "gt6-tree" }
if (-not $BuildDir) { $BuildDir = Join-Path $TreeDir "port-build-win" }
if ($Jobs -le 0)    { $Jobs     = [Math]::Max(1, [Environment]::ProcessorCount) }

function Import-VsDevEnv {
    if ($env:VSCMD_VER -and $env:INCLUDE -and $env:LIB) {
        Write-Host "[env] Using existing Visual Studio environment ($env:VSCMD_VER)" -ForegroundColor DarkGray
        return
    }
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (-not (Test-Path $vswhere)) {
        throw "Visual Studio Installer (vswhere.exe) not found. Run scripts\win_setup.ps1 first."
    }
    $vsPath = (& $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath).Trim()
    if (-not $vsPath) {
        throw "Visual Studio C++ x64 Build Tools not found. Run scripts\win_setup.ps1 for install instructions."
    }
    $vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"
    if (-not (Test-Path $vcvars)) {
        throw "vcvars64.bat not found under $vsPath"
    }
    Write-Host "[env] Importing VS x64 SDK/UCRT from $vsPath" -ForegroundColor Cyan
    $cmdOut = cmd.exe /d /c "`"$vcvars`" >nul 2>&1 && set"
    foreach ($line in $cmdOut) {
        if ($line -match '^([^=]+)=(.*)$') {
            [Environment]::SetEnvironmentVariable($matches[1], $matches[2], "Process")
        }
    }
}

function Resolve-Tool($Name, $Fallbacks) {
    $cmd = Get-Command $Name -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    foreach ($p in $Fallbacks) {
        if (Test-Path $p) { return $p }
    }
    return $null
}

# 1. Ensure Vulkan SDK is on env
if (-not $env:VULKAN_SDK -or -not (Test-Path (Join-Path $env:VULKAN_SDK "Include\vulkan\vulkan.h"))) {
    $latestSdk = Get-ChildItem "C:\VulkanSDK" -Directory -ErrorAction SilentlyContinue |
                 Sort-Object Name -Descending | Select-Object -First 1
    if ($latestSdk -and (Test-Path (Join-Path $latestSdk.FullName "Include\vulkan\vulkan.h"))) {
        $env:VULKAN_SDK = $latestSdk.FullName
    } else {
        throw "LunarG Vulkan SDK not found! Set VULKAN_SDK or run scripts\win_setup.ps1 -Install."
    }
}
Write-Host "[env] VULKAN_SDK = $env:VULKAN_SDK" -ForegroundColor Cyan

# 2. Import VS x64 headers & libraries for clang-cl
Import-VsDevEnv

# 3. Locate clang-cl, lld-link, cmake, ninja
$clangCl = Resolve-Tool "clang-cl.exe" @(
    "C:\Program Files\LLVM\bin\clang-cl.exe",
    "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Tools\Llvm\x64\bin\clang-cl.exe",
    "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Tools\Llvm\x64\bin\clang-cl.exe"
)
if (-not $clangCl) {
    throw "clang-cl.exe not found! Install LLVM (winget install LLVM.LLVM) and reopen PowerShell."
}
$llvmBin = Split-Path $clangCl -Parent
$lldLink = Resolve-Tool "lld-link.exe" @(
    (Join-Path $llvmBin "lld-link.exe"),
    "C:\Program Files\LLVM\bin\lld-link.exe"
)
$cmake = Resolve-Tool "cmake.exe" @("C:\Program Files\CMake\bin\cmake.exe")
$ninja = Resolve-Tool "ninja.exe" @("C:\Program Files\Ninja\ninja.exe")
if (-not $cmake) { throw "cmake.exe not found! Run scripts\win_setup.ps1 -Install." }
if (-not $ninja) { throw "ninja.exe not found! Run scripts\win_setup.ps1 -Install." }

if (-not (Test-Path (Join-Path $TreeDir "recomp\translate.json"))) {
    throw "Lifted game sources not found at $TreeDir\recomp\translate.json. Copy gt6-tree from macOS first."
}

if ($Clean -and (Test-Path $BuildDir)) {
    Write-Host "[clean] Removing $BuildDir ..." -ForegroundColor Yellow
    Remove-Item -Recurse -Force $BuildDir
}

$clangClCmake = $clangCl -replace '\\', '/'
$treeCmake    = $TreeDir -replace '\\', '/'

$cmakeArgs = @(
    "-G", "Ninja",
    "-S", $RepoDir,
    "-B", $BuildDir,
    "-DCMAKE_BUILD_TYPE=$BuildType",
    "-DCMAKE_C_COMPILER=$clangClCmake",
    "-DCMAKE_CXX_COMPILER=$clangClCmake",
    "-DGT6_BUILD_PORT=ON",
    "-DGT6_TREE=$treeCmake",
    "-DGT6_ALLOW_DIRTY_PS3RECOMP=ON",
    "-DPS3RECOMP_RSX_VULKAN=ON"
)
if ($lldLink) {
    $lldCmake = $lldLink -replace '\\', '/'
    $cmakeArgs += "-DCMAKE_LINKER=$lldCmake"
}

Write-Host ""
Write-Host "=================================================================" -ForegroundColor Cyan
Write-Host "  Configuring GT6 Native Windows x86-64 + Vulkan 1.3 (NVIDIA)    " -ForegroundColor Cyan
Write-Host "  Compiler : $clangCl" -ForegroundColor Gray
Write-Host "  BuildDir : $BuildDir ($BuildType, -j $Jobs)" -ForegroundColor Gray
Write-Host "=================================================================" -ForegroundColor Cyan

$sw = [System.Diagnostics.Stopwatch]::StartNew()
& $cmake @cmakeArgs
if ($LASTEXITCODE -ne 0) { throw "CMake configure failed (exit $LASTEXITCODE)" }

if ($ConfigureOnly) {
    Write-Host "[done] Configure-only completed in $([Math]::Round($sw.Elapsed.TotalSeconds, 1))s" -ForegroundColor Green
    exit 0
}

Write-Host ""
Write-Host "[build] Compiling gt6.exe and gt6vol.exe with Ninja (-j $Jobs)..." -ForegroundColor Cyan
& $cmake --build $BuildDir --target gt6 gt6vol -- -j $Jobs
if ($LASTEXITCODE -ne 0) { throw "Build failed (exit $LASTEXITCODE)" }

$exePath = Join-Path $BuildDir "port\gt6.exe"
$volExe  = Join-Path $BuildDir "tools\gt6vol\gt6vol.exe"
$sw.Stop()
Write-Host ""
Write-Host "=================================================================" -ForegroundColor Green
Write-Host "  BUILD SUCCEEDED in $([Math]::Round($sw.Elapsed.TotalSeconds, 1))s!" -ForegroundColor Green
Write-Host "  Game  : $exePath" -ForegroundColor White
Write-Host "  VolCLI: $volExe" -ForegroundColor White
Write-Host "  Launch: .\Play_GT6_Windows_NVIDIA.bat" -ForegroundColor White
Write-Host "=================================================================" -ForegroundColor Green
