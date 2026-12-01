@echo off
rem ===========================================================================
rem  df_75 : R30-A3b - in-game limiter 55 (the k=3 vs k=4 trade-off)
rem
rem  Why: at 55 the two answers are both defensible:
rem    k=3 -> content 110 (91.7%) on a 55 fps base
rem    k=4 -> content 120 on a 30 fps base (more interpolation artifacts)
rem  AIMD default (low=0.97) picks k=4 because 110 < 116.4. Run this group
rem  twice if you want to compare: once plain, once with --df-aimd-low=0.90
rem
rem  PROCEDURE:
rem  1. in-game limiter = 55 fps BEFORE starting
rem  2. same route, do not alt-tab
rem
rem  Criteria (120 s):
rem  <= 1 switch; record WHICH k it settles on and how it looks
rem  content ~110 (k=3) or ~120 (k=4); no 3<->4 loop
rem ===========================================================================
setlocal EnableExtensions
call "%~dp0df__run.bat" "75_limiter55" 55 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-trace --run-sec 120 --metrics-frames"
call :guard "75_limiter55"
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
