@echo off
rem ===========================================================================
rem  df_80 : R30-A6b - legacy path WITH the reachable-rate clamp
rem
rem  Why: the clamped arm of the pair. Same procedure as df_79; the clamp
rem  plus the sticky f_avail must keep k=3 without trials.
rem
rem  PROCEDURE:
rem  1. in-game limiter = 60 fps BEFORE starting
rem  2. at ~20 s set the limiter to 50, keep playing the same route
rem
rem  Criteria (120 s):
rem  0 trials, 0 switches after the limiter change, content 120 (40x3)
rem ===========================================================================
setlocal EnableExtensions
call "%~dp0df__run.bat" "80_caphold_on" 50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-trace --run-sec 120 --metrics-frames --df-supervisor=legacy"
call :guard "80_caphold_on"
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
