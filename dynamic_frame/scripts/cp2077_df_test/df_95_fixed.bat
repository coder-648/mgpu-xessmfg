@echo off
rem ===========================================================================
rem  R81 / 0.1.83 - FIXED-PACE A/B (120 s): same as df_95 but Present on a fixed
rem  vblank grid instead of VRR. This isolates "flicker is VRR/LFC" from
rem  "flicker is DWM composition".
rem
rem  MANUAL: 0-30 gameplay / 30-60 menu / 60-90 gameplay / 90-120 menu
rem  If the flicker DISAPPEARS here but is present in df_95 (VRR), the panel's
rem  VRR/LFC is the remaining cause. If it stays, it is composition (z-order).
rem ===========================================================================
setlocal EnableExtensions
call "%~dp0df__run.bat" "95_fixed" 78 "--df-pace=fixed --interp 3 --interp-start 1 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-probe --df-probe-period-ms 8000 --probe-colour 240 --df-trace --run-sec 120 --metrics-frames"
call :guard "95_fixed"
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
