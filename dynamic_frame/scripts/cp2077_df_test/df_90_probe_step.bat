@echo off
rem ===========================================================================
rem  S1 - probe backoff / TTL across a limiter step
rem
rem  MANUAL: keep the in-game limiter at 40 fps for 0-90 s, then change it to 30 fps.
rem  Purpose: boundary-aware backoff grows the probe interval 8 -> 16 -> 20 s while
rem  f_cap is far from a k boundary; after the step a probe within 20 s must move
rem  k from 3 to 4 (underfill: 30*4 = 120).
rem
rem  Criteria:
rem    K_probe_interval_ms reaches 20000; K_probe_starts total ~8-10
rem    K_f_cap_src stays 1 (probe) - no fallback to median (src=2)
rem    K_f_cap_age_ms < 35000 in every window
rem    by t=110 s: K_k_credit = 4, K_distinct_hz ~120, K_k_switches = 1
rem    K_hold_frames = 0 / K_rep_exact_pct = 0 outside the step
rem  Compare 0.1.66: 14 probes / 120 s + 50 credit timeouts; expect ~half.
rem ===========================================================================
setlocal EnableExtensions
call "%~dp0df__run.bat" "90_probe_step" 40 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-probe --df-probe-period-ms 8000 --df-trace --run-sec 180 --metrics-frames"
call :guard "90_probe_step"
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
