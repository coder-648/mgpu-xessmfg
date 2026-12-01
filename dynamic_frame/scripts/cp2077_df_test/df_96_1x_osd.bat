@echo off
rem ===========================================================================
rem  R78 / 0.1.8x - 1X channel + OSD, 90 s.
rem
rem  MANUAL:
rem    0-10 s  normal gameplay (note the OSD: "x3  FG", mvN/health normal)
rem    10-90 s stay in the menu/settings; in between do one load or fast travel
rem
rem  OSD expectations (x3 must disappear outside gameplay):
rem    menu        -> "x1  1X OFF    ... pair 0/2"
rem    entering    -> "x1  1X ARMED  ... pair 1/2 -> 2/2"
rem    gameplay    -> "x3  FG"
rem  NOTE (0.1.82): the OSD is a SECOND topmost window, which forces DWM composition
rem  and costs the overlay its independent flip (VRR). That is why it is suppressed
rem  under VRR unless --osd is passed - and this script DOES pass --osd on purpose:
rem  this run is about what the OSD shows, not about a clean VRR cadence.
rem
rem  Also: no white dots in the four corners of the menu/loading picture, and
rem  HDR brightness/colour match the in-game picture.
rem
rem  After the run, df_98_verify.bat: K_fg_state should reach 0 (menu/loading),
rem  K_pair_work=0 there, K_gate_frames>0, and there must be no K_loading_* /
rem  K_sys_cpu_pct keys (0.1.78 removed the CPU-high heuristic entirely).
rem ===========================================================================
setlocal EnableExtensions
call "%~dp0df__run.bat" "96_1x_osd" 40 "--df-pace=vrr --df-k-pin --interp 3 --interp-start 1 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-probe --df-probe-period-ms 8000 --probe-colour 240 --df-vrr-floor=60 --osd --df-trace --run-sec 90 --metrics-frames"
call :guard "96_1x_osd"
endlocal
exit /b 0

:guard
set "LABEL=%~1"
set "NEWEST="
for /f "delims=" %%F in ('dir /b /o-d "%DF_LOG%\%LABEL%_*.log" 2^>nul') do (
    if not defined NEWEST set "NEWEST=%DF_LOG%\%%F"
)
if defined NEWEST (
    findstr /c:"dynamic_frame 0.1.8" "%NEWEST%" >nul 2>&1
    if errorlevel 1 (
        echo.
        echo [df] WARNING: %NEWEST%
        echo [df]   does not say "dynamic_frame 0.1.8x" - this run is INVALID.
        echo.
    )
)
exit /b 0
