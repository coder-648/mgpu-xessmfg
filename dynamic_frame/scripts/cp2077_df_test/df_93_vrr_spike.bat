@echo off
rem ===========================================================================
rem  S4 - heavy spike and recovery under the new probe cadence
rem
rem  MANUAL: normal gameplay at limiter 40. At ~30 s enter a heavy scene (target ~30 fps; dense
rem  traffic / many NPCs) for ~8 s, then return to the same normal view.
rem  Purpose: underfill must raise k during the spike, and a probe within 20 s must
rem  bring k back to 3 after the spike.
rem
rem  Criteria:
rem    during the spike: K_underfill = 1 for >=2 windows, K_k_credit 4
rem    after the spike: K_k_credit back to 3 within 20 s, K_k_switches <= 2
rem    K_hold_frames = 0 / K_rep_exact_pct = 0 outside the spike
rem    K_distinct_hz median >= 115 over the whole run
rem  If k stays 4 for >20 s after the spike, probe/TTL is not working.
rem ===========================================================================
setlocal EnableExtensions
call "%~dp0df__run.bat" "93_vrr_spike" 40 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-probe --df-probe-period-ms 8000 --df-trace --run-sec 120 --metrics-frames"
call :guard "93_vrr_spike"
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
