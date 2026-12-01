@echo off
rem ===========================================================================
rem  S3 - k boundary at 33 fps, --df-k-pin-band=0.20 (opt-in)
rem
rem  MANUAL: set the in-game limiter to 33 fps (same scene as df_91).
rem  Purpose: at want=120/33=3.64 the 0.15 band keeps k=3 instead of rounding to 4.
rem  This is an EXPERIMENT: it trades output (33*3 ~99) for fewer k switches at
rem  the 3/4 boundary. It is NOT the default.
rem
rem  Criteria:
rem    K_k_pin_holds > 0, K_k_credit = 3
rem    K_k_switches <= df_91 (the band must not add switches)
rem    K_distinct_hz ~99 (expected tradeoff), K_hold_frames = 0
rem    If distinct stays ~120, the band did not engage (check K_k_pin_band=0.20).
rem ===========================================================================
setlocal EnableExtensions
call "%~dp0df__run.bat" "92_boundary_band" 33 "--mode 4x --interp 2 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-probe --df-probe-period-ms 8000 --df-k-pin-band=0.20 --df-trace --run-sec 120 --metrics-frames"
call :guard "92_boundary_band"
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
