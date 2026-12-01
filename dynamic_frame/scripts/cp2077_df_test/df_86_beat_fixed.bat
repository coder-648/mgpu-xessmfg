@echo off
rem ===========================================================================
rem  df_86 : R55 - non-VRR fractional average (--df-beat)
rem
rem  Why: on a fixed-refresh panel a Present emits k frames at once, so every
rem  batch must occupy a whole number of vblanks. Measured on df_81 (0.1.57):
rem  k=3, 120 Hz, input 39.2 fps (25.5 ms) -> one stall every ~50 batches, and
rem  each stall freezes the WHOLE batch (25 ms = 3 identical frames). Account
rem  read 119/122 but the picture froze once a second.
rem
rem  --df-beat makes the per-batch frame count track Bresenham(T_in/vblank):
rem      3.06 vblanks/input -> 3,3,3,3,4,3,3,3,3,4,...  (mean 3.06)
rem  so sum(frames) = sum(input intervals), the average output is the panel
rem  refresh rate, and there are ZERO duplicate frames. Cost: a 4-frame batch
rem  has 1/4 spacing instead of 1/3 (a 1/12 speed ripple) instead of a 25 ms
rem  freeze.
rem
rem  PROCEDURE: same route and same in-game limiter as df_81, 120 s.
rem
rem  Criteria (compare against df_81 @0.1.57):
rem    K_hold_frames / K_frozen_ms  -> near 0   (df_81: 1 batch/s, 25 ms/s)
rem    K_rep_exact_pct              -> near 0   (df_81: 2.5 %)
rem    K_beat_n                     -> 3 and 4, ratio ~16:1
rem    K_interp_switch_us_max       -> the number that decides if beat is free
rem    F / content                  -> 118-120 (must not drop)
rem ===========================================================================
setlocal EnableExtensions
call "%~dp0df__run.bat" "86_beat_fixed" 60 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-beat --df-trace --run-sec 120 --metrics-frames"
call :guard "86_beat_fixed"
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
