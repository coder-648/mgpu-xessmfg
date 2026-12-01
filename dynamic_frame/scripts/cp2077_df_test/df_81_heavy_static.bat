@echo off
rem ===========================================================================
rem  df_81 : R42-H1 - near-full GPU load, STATIC scene (the baseline for this round)
rem
rem  SETUP: raise the load until K_game_gpu_pct >= 90 (4K + RT Overdrive, or
rem         1440p + RT Ultra with DLSS off). In-game frame cap: OFF.
rem         Stand still in a dense area (Japan Town crossing).
rem  WHY  : every run so far had 23-45% GPU busy; this is the first one where
rem         the card is the constraint. k should settle and stay there.
rem  PASS : gpu_pct >= 90; 0 switches; content >= 0.90*C_eff for >=95% of time;
rem         K_vb_miss <= 1 per 10 s; K_pace_idle = 0 (no false idle).
rem ===========================================================================
setlocal EnableExtensions
call "%~dp0df__run.bat" "81_heavy_static" "?" "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-trace --run-sec 120 --metrics-frames"
call :guard "81_heavy_static"
endlocal
exit /b 0

:guard
set "LABEL=%~1"
set "NEWEST="
for /f "delims=" %%F in ('dir /b /o-d "%DF_LOG%\%LABEL%_*.log" 2^>nul') do (
    if not defined NEWEST set "NEWEST=%DF_LOG%\%%F"
)
if defined NEWEST (
    findstr /c:"dynamic_frame 0.1.75" "%NEWEST%" >nul 2>&1
    if errorlevel 1 (
        echo.
        echo [df] WARNING: %NEWEST%
        echo [df]   does not say "dynamic_frame 0.1.75" - this group is INVALID.
        echo.
    )
)
exit /b 0
