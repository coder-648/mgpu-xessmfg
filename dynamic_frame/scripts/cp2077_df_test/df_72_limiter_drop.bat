@echo off
rem ===========================================================================
rem  df_72 : T4-Q4 - limiter DROP that the probe cannot see (underfill monitor)
rem
rem  Why: R17 (0.1.20) added the steady-state underfill monitor (2 ticks of
rem  out<98%R with waitShare low -> f_avail = measured rate). R20 (0.1.22) made
rem  the same attribution gates apply to the capped evidence, and excluded the
rem  probe window. This group is the only one that must make the monitor fire.
rem
rem  PROCEDURE:
rem    1. in-game limiter = 60 fps before starting (the scene must hold ~60)
rem    2. start; at ~15 s set the limiter to 55
rem    3. probe period is 30 s on purpose, so the probe MISSES the change
rem
rem  Expected sequence:
rem    k=2 (60 content) -> limiter 55 -> out drops to ~110 -> K_underfill=1
rem    -> within ~2 s the monitor records f_avail=55 -> k=3 (target 40, out=120)
rem
rem  Criteria (120 s):
rem    a change 2->3 within 8 s of the drop; total switches <= 1
rem    K_underfill = 1 on at least one window; out >= 117 after the change
rem    no kind=trial result=2 (this is a rate correction, not a failed trial)
rem
rem  If the scene cannot hold 60 this group is invalid (check I_game_ms ~16.7).
rem ===========================================================================
setlocal EnableExtensions
call "%~dp0df__run.bat" "72_limiter_drop" 60 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 30000 --df-trace --run-sec 120 --metrics-frames"
call :guard "72_limiter_drop"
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
        echo [df]   does not say "dynamic_frame 0.1.75" - the monitor fields are
        echo [df]   missing. This group is INVALID.
        echo.
    )
)
exit /b 0
