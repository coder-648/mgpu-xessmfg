@echo off
rem ===========================================================================
rem  R78 / 0.1.8x - DEFAULT form: VRR + k-pin + arrival-driven, 120 s.
rem
rem  MANUAL cadence (same as df_94 so the numbers stay comparable):
rem    0-30 s   normal gameplay
rem    30-60 s  open the game menu/settings (do not change any value)
rem    60-90 s  back to gameplay
rem    90-120 s menu again
rem
rem  What 0.1.8x must show:
rem    * K_fg_state 0 -> 1 -> 2; K_xefg_enabled only 1 in RUN; K_pair_work=0 in OFF
rem    * K_fg_flag_valid=1 means the explicit fg_enabled broadcast is live
rem      (0 = the game still runs the old fakerFG/producer)
rem    * no K_sys_cpu_pct / K_loading_* / K_pace_60 in the metrics any more
rem    * OSD in the menu: "x1  1X OFF ... pair 0/2" (not x3), no white corner dots
rem    * no "xefg error", no "pres=1000", no "consumer DEVICE LOST"
rem  Run df_98_verify.bat afterwards to check all of it automatically.
rem ===========================================================================
setlocal EnableExtensions
call "%~dp0df__run.bat" "95_default_vrr" 78 "--df-pace=vrr --df-k-pin --interp 3 --interp-start 1 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-probe --df-probe-period-ms 8000 --probe-colour 240 --df-vrr-floor=60 --df-trace --run-sec 120 --metrics-frames"
call :guard "95_default_vrr"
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
    findstr /c:"consumer DEVICE LOST" "%NEWEST%" >nul 2>&1
    if not errorlevel 1 (
        echo.
        echo [df] WARNING: the consumer LOST the AMD device in this run.
        echo [df]   next: df_95_lowvram.bat (--no-upsample --df-k-max=3)
        echo.
    )
)
exit /b 0
