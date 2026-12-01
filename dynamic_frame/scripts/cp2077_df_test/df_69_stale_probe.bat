@echo off
rem ===========================================================================
rem  df_69 : T4-Q1 - stale probe vs the rate limiter (THE core R16 check)
rem
rem  Why: R14 (0.1.17) showed that one fresh probe of 60 keeps k=2 alive even
rem  after the user sets a 50 fps limiter, producing 2<->3 churn. R16 (0.1.19+)
rem  adds "achievable evidence" (waitShare low + input below target, 3 ticks)
rem  and a sticky f_avail; R18 requires two consecutive probes to clear it.
rem
rem  PROCEDURE (the 20 s switch is what creates the stale probe):
rem    1. in-game limiter = 60 fps (or off) before starting
rem    2. start this script, do NOT alt-tab
rem    3. at ~20 s set the limiter to 50 fps, keep playing the same route
rem
rem  Expect in the log:
rem    "df cap: hold=on (capped evidence clamps f_cap), band=off, underfill-guard=on"
rem    "df state: f_cap=50.0x fps (capped) ... capped=3"
rem  Expect in the data (180 s):
rem    K_k_switches increases by <= 1 AFTER the change; F_xn ends at 3.00
rem    K_f_cap_src = 5 and K_capped = 1 on some windows; K_f_avail_hz ~= 50
rem    M5_hold3 >= 98%; at most one kind=trial with result=2
rem
rem  Invalid: no "kind=probe" in events, K_epoch != 0, or no "dynamic_frame 0.1.75"
rem  in the first log line (then the new fields are missing).
rem ===========================================================================
setlocal EnableExtensions
call "%~dp0df__run.bat" "69_stale_probe" 50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-trace --run-sec 180 --metrics-frames"
call :guard "69_stale_probe"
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
        echo [df]   does not say "dynamic_frame 0.1.75" - K_underfill / K_f_avail_hz /
        echo [df]   K_capped / bound_by may be missing. This group is INVALID.
        echo.
    )
)
exit /b 0
