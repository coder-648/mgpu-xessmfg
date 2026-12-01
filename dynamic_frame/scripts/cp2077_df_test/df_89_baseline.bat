@echo off
rem ===========================================================================
rem  df_89 : R63 - DEFAULT BASELINE (no pacing / k flags at all)
rem
rem  Purpose: prove that 0.1.66 defaults ARE the measured final form:
rem    pace   = vrr (arrival-driven, slot=0, Present sync 1)
rem    k-pin  = ON (k = round(C/f_cap), input-first)
rem    window = auto (vmin = the panel's current refresh) .. 48 Hz
rem
rem  PREREQUISITE (same as df_88):
rem   1. monitor OSD   : FreeSync / Adaptive-Sync = ON
rem   2. AMD Adrenalin : Display -> AMD FreeSync = ON
rem   3. Windows       : Settings -> Display -> Graphics -> VRR = ON
rem   4. only the AMD (frame-gen card) input active
rem   5. the OSD refresh rate MOVES between 48 and 120 while playing
rem
rem  This script deliberately does NOT pass:
rem    --df-pace=vrr --df-k-pin --df-vrr-min=120 --df-vrr-max=48
rem  df_88 passes them explicitly; the two runs must agree column by column.
rem
rem  Criteria (compare with df_88_vrr.bat):
rem    K_pace_mode      = 1              <- the default, not an explicit flag
rem    K_k_pin          = 1
rem    K_k_max          = 0
rem    K_vrr_min_hz     = 120 (the panel's current refresh at run time)
rem    K_vrr_max_hz     = 48
rem    K_hold_frames    = 0
rem    K_rep_exact_pct  = 0
rem    K_k_credit       = 3, K_k_switches = 0
rem    I_game_ms        25-28.6 (35-40 fps, not throttled)
rem  0.1.67 additions (R64):
rem    K_probe_starts   ~6 total (steady scenes back off 8->16->20 s)
rem    K_probe_interval_ms  reaches 20000
rem    K_k_pin_holds    = 0 in steady state (want 3.07 is far from a boundary)
rem    Present credit timeouts roughly halve (fewer 350 ms releases)
rem  On a non-VRR panel this run is EXPECTED to be worse - use --df-pace=fixed.
rem ===========================================================================
setlocal EnableExtensions
call "%~dp0df__run.bat" "89_baseline" 60 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-probe --df-probe-period-ms 8000 --df-trace --run-sec 120 --metrics-frames"
call :guard "89_baseline"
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
