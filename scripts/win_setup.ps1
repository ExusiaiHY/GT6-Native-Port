<#
.SYNOPSIS
    Check and install Windows x86-64 + NVIDIA Vulkan 1.3 build prerequisites for
    Gran Turismo 6 Native Recompiled Port (Zero RPCS3).

.DESCRIPTION
    Verifies NVIDIA GPU/driver, LunarG Vulkan SDK (with glslang/SPIRV libraries),
    LLVM Clang (clang-cl + lld-link), Visual Studio C++ Build Tools, CMake, Ninja,
    Python 3, and the copied gt6-tree game assets.

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File .\scripts\win_setup.ps1
    powershell -ExecutionPolicy Bypass -File .\scripts\win_setup.ps1 -Install
#>
[CmdletBinding()]
param(
    [switch]$Install,
    [string]$TreeDir = ""
)

$ErrorActionPreference = "Stop"

$RepoDir = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$RootDir = (Resolve-Path (Join-Path $RepoDir "..")).Path
if (-not $TreeDir) { $TreeDir = Join-Path $RootDir "gt6-tree" }

function Write-Status($Label, $Ok, $Detail) {
    $tag = if ($Ok) { "[OK]  " } else { "[MISS]" }
    $color = if ($Ok) { "Green" } else { "Yellow" }
    Write-Host "$tag " -ForegroundColor $color -NoNewline
    Write-Host ("{0,-24} {1}" -f $Label, $Detail)
}

function Find-VulkanSdk {
    if ($env:VULKAN_SDK -and (Test-Path (Join-Path $env:VULKAN_SDK "Include\vulkan\vulkan.h"))) {
        return $env:VULKAN_SDK
    }
    $candidates = Get-ChildItem "C:\VulkanSDK" -Directory -ErrorAction SilentlyContinue |
                  Sort-Object Name -Descending
    foreach ($c in $candidates) {
        if (Test-Path (Join-Path $c.FullName "Include\vulkan\vulkan.h")) {
            return $c.FullName
        }
    }
    return $null
}

function Find-ClangCl {
    $cmd = Get-Command "clang-cl.exe" -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    $paths = @(
        "C:\Program Files\LLVM\bin\clang-cl.exe",
        "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Tools\Llvm\x64\bin\clang-cl.exe",
        "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Tools\Llvm\x64\bin\clang-cl.exe",
        "C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Tools\Llvm\x64\bin\clang-cl.exe",
        "C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Tools\Llvm\x64\bin\clang-cl.exe"
    )
    foreach ($p in $paths) {
        if (Test-Path $p) { return $p }
    }
    return $null
}

function Find-VsInstall {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (-not (Test-Path $vswhere)) { return $null }
    $p = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2>$null
    if ($p -and (Test-Path $p)) { return $p.Trim() }
    return $null
}

Write-Host "=================================================================" -ForegroundColor Cyan
Write-Host "  Gran Turismo 6 Native Windows x86-64 + NVIDIA RTX Setup Check  " -ForegroundColor Cyan
Write-Host "  100% Native Static Recompile | Vulkan 1.3 | Zero RPCS3         " -ForegroundColor Cyan
Write-Host "=================================================================" -ForegroundColor Cyan
Write-Host ""

$missingWinget = @()

# 1. NVIDIA GPU & Driver
$nvidiaSmi = Get-Command "nvidia-smi.exe" -ErrorAction SilentlyContinue
if ($nvidiaSmi) {
    $gpuInfo = (& $nvidiaSmi.Source --query-gpu=name,driver_version,memory.total --format=csv,noheader 2>$null) -join " | "
    Write-Status "NVIDIA GPU" $true $gpuInfo
} else {
    Write-Status "NVIDIA GPU" $false "nvidia-smi not found (install latest NVIDIA Game Ready / Studio Driver)"
}

# 2. Vulkan Runtime DLL
$vkDll = Join-Path $env:WINDIR "System32\vulkan-1.dll"
Write-Status "Vulkan Runtime" (Test-Path $vkDll) $(if (Test-Path $vkDll) { $vkDll } else { "Missing System32\vulkan-1.dll (reinstall NVIDIA driver)" })

# 3. LunarG Vulkan SDK (needed for vulkan.h + glslang HLSL->SPIR-V libs)
$vkSdk = Find-VulkanSdk
$glslangOk = $false
if ($vkSdk) {
    $glslangLib = Join-Path $vkSdk "Lib\glslang.lib"
    $glslangOk = Test-Path $glslangLib
    Write-Status "LunarG Vulkan SDK" $glslangOk $(if ($glslangOk) { "$vkSdk (glslang.lib found)" } else { "$vkSdk found, but Lib\glslang.lib is missing - reinstall SDK with Shader Toolchain / glslang" })
} else {
    Write-Status "LunarG Vulkan SDK" $false "Not found (install KhronosGroup.VulkanSDK from https://vulkan.lunarg.com/sdk/home#windows)"
    $missingWinget += "KhronosGroup.VulkanSDK"
}

# 4. LLVM Clang (mandatory: MSVC cl.exe cannot compile SPU musttail / __int128)
$clangCl = Find-ClangCl
Write-Status "LLVM clang-cl" ([bool]$clangCl) $(if ($clangCl) { $clangCl } else { "Not found (REQUIRED - MSVC cl.exe is unsupported for SPU musttail)" })
if (-not $clangCl) { $missingWinget += "LLVM.LLVM" }

# 5. Visual Studio C++ Build Tools (provides Windows SDK + UCRT headers/libs)
$vsPath = Find-VsInstall
Write-Status "VS C++ SDK/CRT" ([bool]$vsPath) $(if ($vsPath) { $vsPath } else { "Not found (install Visual Studio 2022 Build Tools with 'Desktop development with C++')" })

# 6. CMake & Ninja & Python
$cmake = Get-Command "cmake.exe" -ErrorAction SilentlyContinue
Write-Status "CMake" ([bool]$cmake) $(if ($cmake) { $cmake.Source } else { "Not found" })
if (-not $cmake) { $missingWinget += "Kitware.CMake" }

$ninja = Get-Command "ninja.exe" -ErrorAction SilentlyContinue
Write-Status "Ninja" ([bool]$ninja) $(if ($ninja) { $ninja.Source } else { "Not found" })
if (-not $ninja) { $missingWinget += "Ninja-build.Ninja" }

$py = Get-Command "python.exe" -ErrorAction SilentlyContinue
Write-Status "Python 3" ([bool]$py) $(if ($py) { $py.Source } else { "Optional (needed only for scripts/tools)" })

# 7. GT6 Tree Assets (copied from macOS)
Write-Host ""
Write-Host "Checking GT6 assets in: $TreeDir" -ForegroundColor Cyan
$elfPath  = Join-Path $TreeDir "decrypted\dev_bdvd\PS3_GAME\USRDIR\EMAIN.SELF.elf"
$discPath = Join-Path $TreeDir "dev_bdvd\PS3_GAME\USRDIR\GT.VOL"
$recomp   = Join-Path $TreeDir "recomp\translate.json"
$saveDir  = Join-Path $TreeDir "play-user"

Write-Status "EMAIN.SELF.elf" (Test-Path $elfPath) $(if (Test-Path $elfPath) { "Found" } else { "Missing: $elfPath" })
Write-Status "GT.VOL (disc)"  (Test-Path $discPath) $(if (Test-Path $discPath) { "Found" } else { "Missing: $discPath" })
Write-Status "Lifted C/C++"   (Test-Path $recomp) $(if (Test-Path $recomp) { "Found (no re-lifting needed!)" } else { "Missing: $recomp" })
Write-Status "User Saves"     (Test-Path $saveDir) $(if (Test-Path $saveDir) { "Found (migrated from macOS)" } else { "Not present yet (will auto-init on first launch)" })

if ($Install -and $missingWinget.Count -gt 0) {
    $winget = Get-Command "winget.exe" -ErrorAction SilentlyContinue
    if (-not $winget) {
        Write-Warning "winget is not available. Please install missing packages manually."
    } else {
        Write-Host ""
        Write-Host "Installing missing tools via winget..." -ForegroundColor Cyan
        foreach ($pkg in $missingWinget) {
            Write-Host "  -> winget install --id $pkg -e" -ForegroundColor Gray
            & winget install --id $pkg -e --accept-package-agreements --accept-source-agreements
        }
        Write-Host ""
        Write-Host "Install finished! Please OPEN A NEW PowerShell window so updated PATH / VULKAN_SDK take effect." -ForegroundColor Green
    }
} elseif ($missingWinget.Count -gt 0) {
    Write-Host ""
    Write-Host "Tip: Run with -Install to auto-install missing tools via winget:" -ForegroundColor Yellow
    Write-Host "  powershell -ExecutionPolicy Bypass -File `"$PSCommandPath`" -Install" -ForegroundColor White
}

if (-not $vsPath) {
    Write-Host ""
    Write-Host "Visual Studio C++ Build Tools command (if not installed):" -ForegroundColor Yellow
    Write-Host "  winget install Microsoft.VisualStudio.2022.BuildTools --override `"--quiet --wait --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended`"" -ForegroundColor White
}

Write-Host ""
Write-Host "Next step once all [OK]:" -ForegroundColor Cyan
Write-Host "  powershell -ExecutionPolicy Bypass -File `"$(Join-Path $PSScriptRoot 'win_build.ps1')`"" -ForegroundColor White
