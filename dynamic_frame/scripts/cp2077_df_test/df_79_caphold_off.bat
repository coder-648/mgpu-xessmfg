@echo off
rem ===========================================================================
rem  df_79 : R30-A6a - legacy path, no reachable-rate clamp (control)
rem
rem  Why: cap-hold only exists on the legacy path, so this pair is run with
rem  --df-supervisor=legacy. A = clamp OFF: a stale 60 probe can pull k back
rem  to 2 after the limiter drops to 50 (the original R16 finding).
rem
rem  PROCEDURE:
rem  1. in-game limiter = 60 fps BEFORE starting
rem  2. at ~20 s set the limiter to 50, keep playing the same route
rem
rem  Criteria (120 s):
rem  expect a failed up-shift: kind=trial result=2, K_f_avail_hz ~= 50
rem  at most 2 attempts in 180 s, no 3 s loop
rem ===========================================================================
setlocal EnableExtensions
call "%~dp0df__run.bat" "79_caphold_off" 50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-trace --run-sec 120 --metrics-frames --df-cap-hold=0 --df-supervisor=legacy"
call :guard "79_caphold_off"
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
