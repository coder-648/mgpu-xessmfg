@echo off
rem ===========================================================================
rem  S5 - consumer FG gate: menu/loading stays live via 1X
rem
rem  MANUAL: 0-30 s normal gameplay; 30-60 s open the game menu/settings (do not
rem  change values); 60-90 s resume gameplay; 90-120 s open the menu again.
rem  Purpose: verify the consumer-side FG gate (0.1.68). The game turns DLSS-G OFF
rem
rem  Criteria:
rem    in the menu: K_fg_gate=1, K_gate_frames>0, K_gate_enters~2; distinct ~game rate
rem    (no 10s+ freeze). fakerFG log: mode=0 on entry, mode=1 on return
rem    after resume: K_fg_gate=0, hold/rep=0, K_k_credit=3, and note whether the
rem    picture flickers for a few seconds (record it).
rem  loading: K_floor_frames>0 (VRR floor) and 0.1.70 P2: K_sys_cpu_pct>90,
rem  K_loading_safe=1, K_1x_mode=1, K_safe_frames>0, K_distinct~60 (fixed 60 Hz).
rem  K_layout_changes>0 means the game changed render size (DLSS preset/DRS):
rem  that re-creates the local inputs and can black-flash for a frame. Do NOT
rem  change DLSS quality/FG settings during this run. --probe-colour 240 also
rem  logs "BLACK CAPTURE" when the game itself is black.
rem ===========================================================================
setlocal EnableExtensions
call "%~dp0df__run.bat" "94_idle_menu" 40 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-probe --df-probe-period-ms 8000 --probe-colour 240 --df-vrr-floor=60 --df-loading-60 --df-loading-cpu=90 --df-trace --run-sec 120 --metrics-frames"
call :guard "94_idle_menu"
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
