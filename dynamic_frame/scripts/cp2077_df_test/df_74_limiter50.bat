@echo off
rem ===========================================================================
rem  df_74 : R30-A3a - in-game limiter 50 (k must be 3, no switching)
rem
rem  Why: with a 50 fps limiter the input target for k=3 is 40 and content = 120.
rem  AIMD must hold k=3 with zero switching; k=2 would be 100 (<0.97R) and
rem  k=4 would be 30x4 = 120 but on a 30 fps base - not what a 50 cap should do.
rem
rem  PROCEDURE:
rem  1. in-game limiter = 50 fps BEFORE starting
rem  2. same route as the other A3 groups, do not alt-tab
rem
rem  Criteria (120 s):
rem  0 switches, content ~120, K_underfill = 0
rem  any df aimd: line here is a defect (report it)
rem ===========================================================================
setlocal EnableExtensions
call "%~dp0df__run.bat" "74_limiter50" 50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-trace --run-sec 120 --metrics-frames"
call :guard "74_limiter50"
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
