@echo off
rem ===========================================================================
rem  S2 - k boundary at 33 fps, DEFAULT (pure round, band=0)
rem
rem  MANUAL: set the in-game limiter to 33 fps and leave it there.
rem  Purpose: f_cap ~33 -> round(120/33) = 4. This is the reference for S3.
rem  Default 0.1.67 must NOT change k selection (band=0).
rem
rem  Criteria:
rem    K_k_credit = 4 (or 3->4 once at start), K_k_pin_holds = 0
rem    K_distinct_hz ~120 (33*4 is capped by the panel)
rem    K_hold_frames = 0 / K_rep_exact_pct = 0
rem    I_game_ms ~30.3 (33 fps, credit target 30 < 33 so not throttled)
rem  A/B partner: df_92_boundary_band.bat (same limiter, band=0.20).
rem ===========================================================================
setlocal EnableExtensions
call "%~dp0df__run.bat" "91_boundary_round" 33 "--mode 4x --interp 2 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-probe --df-probe-period-ms 8000 --df-trace --run-sec 120 --metrics-frames"
call :guard "91_boundary_round"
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
