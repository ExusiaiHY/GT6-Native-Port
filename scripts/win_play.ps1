<#
.SYNOPSIS
    Launch Gran Turismo 6 Native Windows x86-64 + NVIDIA RTX Vulkan 1.3 (60 FPS).

.DESCRIPTION
    Zero RPCS3. Runs the natively compiled gt6.exe with NVIDIA RTX Vulkan 1.3
    optimizations (3-slot async command ring, RenderPass coalescing, 64 MB VRAM
    slab sub-allocator, persistent disk SASS VkPipelineCache + SPIR-V cache,
    16x anisotropic filtering, MAILBOX low-latency present, and 60 FPS unlock).

.EXAMPLE
    .\scripts\win_play.ps1
    .\scripts\win_play.ps1 -Fullscreen
    .\scripts\win_play.ps1 -Res 2160 -PresentMode mailbox -Perf
#>
[CmdletBinding()]
param(
    [string]$TreeDir = "",
    [string]$BuildDir = "",
    [ValidateSet("720", "1080", "1440", "2160")]
    [string]$Res = "1080",
    [ValidateSet("mailbox", "fifo", "immediate")]
    [string]$PresentMode = "mailbox",
    [switch]$Fullscreen,
    [switch]$NoUnlock60,
    [switch]$Perf,
    [switch]$NoTitleStats,
    [string]$LooseRoot = "",
    [switch]$PureLoose,
    [string[]]$ExtraArgs = @()
)

$ErrorActionPreference = "Stop"

$RepoDir  = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$RootDir  = (Resolve-Path (Join-Path $RepoDir "..")).Path
if (-not $TreeDir)  { $TreeDir  = Join-Path $RootDir "gt6-tree" }
if (-not $BuildDir) { $BuildDir = Join-Path $TreeDir "port-build-win" }

$Gt6Exe   = Join-Path $BuildDir "port\gt6.exe"
$ElfPath  = Join-Path $TreeDir "decrypted\dev_bdvd\PS3_GAME\USRDIR\EMAIN.SELF.elf"
$DiscRoot = Join-Path $TreeDir "dev_bdvd"
$PlaySeed = Join-Path $TreeDir "play-seed"
$PlayUser = Join-Path $TreeDir "play-user"
$ModRoot  = Join-Path $RootDir "gt6-mods\vfs-override"

if (-not (Test-Path $Gt6Exe)) {
    Write-Host "[ERROR] gt6.exe not found at: $Gt6Exe" -ForegroundColor Red
    Write-Host "        Build it first with:" -ForegroundColor Yellow
    Write-Host "        powershell -ExecutionPolicy Bypass -File `"$(Join-Path $PSScriptRoot 'win_build.ps1')`"" -ForegroundColor White
    exit 1
}
if (-not (Test-Path $ElfPath) -or -not (Test-Path $DiscRoot)) {
    Write-Host "[ERROR] Missing game files under $TreeDir (EMAIN.SELF.elf or dev_bdvd)." -ForegroundColor Red
    exit 1
}

# Initialize persistent user save directory on first launch
if (-not (Test-Path (Join-Path $PlayUser "prepare.json"))) {
    if (Test-Path (Join-Path $PlaySeed "prepare.json")) {
        Write-Host "[init] Initializing play-user from play-seed..." -ForegroundColor Cyan
        Copy-Item -Recurse -Force $PlaySeed $PlayUser
    } else {
        New-Item -ItemType Directory -Force -Path (Join-Path $PlayUser "dev_hdd0\game") | Out-Null
        New-Item -ItemType Directory -Force -Path (Join-Path $PlayUser "dev_hdd0\home\00000001\savedata") | Out-Null
        New-Item -ItemType Directory -Force -Path (Join-Path $PlayUser "dev_hdd1") | Out-Null
        '{"tool": "launcher", "source": {"title_id": "BCAS25018", "final_app_ver": "01.00"}, "applied": []}' |
            Set-Content -Encoding ASCII (Join-Path $PlayUser "prepare.json")
    }
}

# Persistent shader + NVIDIA SASS binary pipeline cache
$CacheDir = Join-Path $TreeDir "shader-cache\win-nvidia"
$SpvDir   = Join-Path $CacheDir "spirv"
New-Item -ItemType Directory -Force -Path $SpvDir | Out-Null

# Core PS3 / GT6 runtime config
$env:PS3_LANG       = if ($env:PS3_LANG) { $env:PS3_LANG } else { "10" } # Traditional Chinese (BCAS25018)
$env:PS3_TITLE      = "Gran Turismo 6"
$env:PS3_VIDEO_RES  = $Res
$env:PS3_VFS_ROOT   = $DiscRoot
$env:PS3_HDD0_ROOT  = Join-Path $PlayUser "dev_hdd0"
$env:PS3_HDD1_ROOT  = Join-Path $PlayUser "dev_hdd1"
$env:PS3_DMUX_PAMF  = "1"

if ((Test-Path $ModRoot) -and ((Get-ChildItem $ModRoot -ErrorAction SilentlyContinue).Count -gt 0)) {
    $env:PS3_MOD_ROOT = $ModRoot
}
if ($LooseRoot) {
    $env:PS3_VOL_LOOSE_ROOT = (Resolve-Path $LooseRoot).Path
    if ($PureLoose) {
        $env:PS3_VOL_PURE_LOOSE = "1"
    } else {
        Remove-Item Env:PS3_VOL_PURE_LOOSE -ErrorAction SilentlyContinue
    }
    Write-Host "[gt6vol-vfs] Loose-file root: $($env:PS3_VOL_LOOSE_ROOT) (PureLoose=$PureLoose)" -ForegroundColor Cyan
}

# NVIDIA RTX Vulkan 1.3 60 FPS tuning
$env:PS3RECOMP_VK_WINDOW         = "1"
$env:PS3RECOMP_VK_GUEST_PROGRAMS = "1"
$env:VK_DRAW_BATCH               = "1"
$env:PS3RECOMP_VK_PRESENT_MODE   = $PresentMode
$env:PS3RECOMP_VK_TITLE_STATS    = if ($NoTitleStats) { "0" } else { "1" }
$env:PS3RECOMP_VK_FULLSCREEN     = if ($Fullscreen) { "1" } else { "0" }
$env:PS3_ANISO                   = if ($env:PS3_ANISO) { $env:PS3_ANISO } else { "16" }
$env:PS3RECOMP_SPIRV_CACHE       = $SpvDir
$env:PS3RECOMP_VK_PIPELINE_CACHE = Join-Path $CacheDir "vk_pipeline_cache.bin"
$env:PS3RECOMP_ASYNC_PIPELINE    = "1"
$env:PS3RECOMP_ENG_ENCODE_ASYNC  = "1"
$env:PS3RECOMP_ENG_ASYNC_FLUSH   = "512"
$env:GT6_UNLOCK_60FPS            = if ($NoUnlock60) { "0" } else { "1" }

# Clear any headless / muted test flags
Remove-Item Env:PS3RECOMP_VK_HEADLESS -ErrorAction SilentlyContinue
Remove-Item Env:PS3RECOMP_AUDIO_NULL  -ErrorAction SilentlyContinue
Remove-Item Env:PAD_NO_HOST           -ErrorAction SilentlyContinue
Remove-Item Env:PAD_NO_KEYBOARD       -ErrorAction SilentlyContinue

if ($Perf) {
    $perfPath = Join-Path $PlayUser "perf-win.jsonl"
    $env:PS3RECOMP_PERF      = "1"
    $env:PS3RECOMP_PERF_PATH = $perfPath
    Write-Host "[perf] Telemetry enabled -> $perfPath" -ForegroundColor Yellow
}

Write-Host "=================================================================" -ForegroundColor Cyan
Write-Host "  Gran Turismo 6 (BCAS25018) - Windows x86-64 NVIDIA Vulkan 1.3  " -ForegroundColor Cyan
Write-Host "  Zero RPCS3 | Native AVX2 + SPU musttail + RTX Vulkan + WASAPI  " -ForegroundColor Cyan
Write-Host "=================================================================" -ForegroundColor Cyan
Write-Host "  Resolution   : ${Res}p   |  Present: $PresentMode  |  60FPS Unlock: $($env:GT6_UNLOCK_60FPS)"
Write-Host "  Hotkeys      : Alt+Enter / F11 = Borderless Fullscreen | F3 = Titlebar FPS/VRAM HUD"
Write-Host "  Controls     : Xbox/XInput Controller (auto) or Keyboard:"
Write-Host "                 Arrows = D-Pad/Steer | Space/Z = Cross | X/Esc = Circle"
Write-Host "                 A = Square (Brake) | S = Triangle | Q/W = L1/R1 | Enter = START"
Write-Host ""

& $Gt6Exe $ElfPath @ExtraArgs
exit $LASTEXITCODE
