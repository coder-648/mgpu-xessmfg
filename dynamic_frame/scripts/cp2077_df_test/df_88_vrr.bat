@echo off
rem ===========================================================================
rem  df_88 : R59 - VRR (FreeSync) pacing: present-on-arrival, panel follows
rem
rem  PREREQUISITE (do this first, otherwise this group looks identical to df_87):
rem   1. monitor OSD      : FreeSync / Adaptive-Sync = ON
rem   2. AMD Adrenalin    : Display -> AMD FreeSync = ON (for this display)
rem   3. Windows          : Settings -> Display -> Graphics -> Variable refresh rate = ON
rem   4. only the AMD input active (disable the NVIDIA display in Windows)
rem   5. verify: the monitor OSD refresh rate MOVES between 48 and 120 while playing
rem
rem  What changed in 0.1.62 (vs df_87):
rem   * df_pace_period(vrr) used 1000/(k*f_in) = 8.9 ms per batch -> 3x oversupply.
rem     Now it is 1000/f_in (one batch per input interval) and the VRR window is
rem     applied to the per-FRAME period (p/k).
rem   * Present() uses SyncInterval 1 in vrr mode (ALLOW_TEARING still forces 0)
rem     so the scanout follows the frame instead of being snapped to a 120 Hz grid.
rem
rem  Criteria:
rem    K_pace_mode          = 1
rem    K_pace_period_ms     ~ 25-29 ms and MOVING (not a constant 25.000)
rem    K_hold_frames        -> 0        <- the whole point (no duplicate batches)
rem    K_rep_exact_pct      -> 0
rem    K_vb_miss            <= 1
rem    K_k_credit           = 3 (k-pin still owns the input target)
rem    I_game_ms            25-28.6 ms (35-40 fps, not throttled)
rem ===========================================================================
setlocal EnableExtensions
call "%~dp0df__run.bat" "88_vrr" 60 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-probe --df-probe-period-ms 8000 --df-k-pin --df-pace=vrr --df-vrr-min=120 --df-vrr-max=48 --df-trace --run-sec 120 --metrics-frames"
call :guard "88_vrr"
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
