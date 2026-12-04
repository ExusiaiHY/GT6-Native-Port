@echo off
setlocal
if exist "%~dp0scripts\win_play.ps1" (
    set "PLAY_SCRIPT=%~dp0scripts\win_play.ps1"
) else (
    set "PLAY_SCRIPT=%~dp0gt6-macos\scripts\win_play.ps1"
)
powershell -NoProfile -ExecutionPolicy Bypass -File "%PLAY_SCRIPT%" %*
if errorlevel 1 (
    echo.
    echo [GT6] Exited with code %errorlevel%.
    pause
)
