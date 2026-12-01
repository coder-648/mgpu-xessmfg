@echo off
rem ===========================================================================
rem  df_85 : R42-H5 - 4K OUTPUT so OUR interpolation cost competes with the game
rem
rem  SETUP: 4K output (our copies + interpolation are at their most expensive),
rem         heavy in-game settings, cap OFF, stand still.
rem  WHY  : K_game_gpu_ms - K_game_gpu_only_ms is our share; at 4K it should
rem         be visible, and A18b must refuse to raise k instead of thrashing.
rem  PASS : K_game_gpu_ms - only > 1 ms; any "df gpu: k=... refused" line is
rem         followed by a stable k (no oscillation).
rem ===========================================================================
setlocal EnableExtensions
call "%~dp0df__run.bat" "85_heavy_fgcost" "?" "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-trace --run-sec 120 --metrics-frames"
call :guard "85_heavy_fgcost"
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
