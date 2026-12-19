@echo off
rem ===========================================================================
rem  v0.1.99 - capability-interval acceptance (VRR + k-pin), 120 s.
rem
rem  What this run is for:
rem    * fakerFG installs the ExecuteCommandLists observer -> frame-begin GPU
rem      timestamps (api v6 frame_begin). Without it there is no K_cap_*.
rem    * the producer publishes DfSync::cap once per second: lo (delivered),
rem      hi (per-frame GPU busy), bind, wait% -> K_cap_* in windows.jsonl.
rem    * invariant I2: K_cap_busy_ms <= K_cap_period_ms in EVERY window.
rem    * probe demotion: is still passed, but it only opens when the
rem      interval spans a gear and we are throttling. "Present credit timeout"
rem      in the producer log should therefore be near zero.
rem
rem  MANUAL: play normally for the whole 120 s (menus are optional; the
rem  capability window keeps running while you are in the game).
rem  Afterwards run df_98_verify.bat - it checks K_cap_* / I2 / version.
rem
rem  Settings are the 0.1.8x baseline (df_95) with a longer probe period and
rem  --report 20 so more windows land in windows.jsonl.
rem ===========================================================================
setlocal EnableExtensions
call "%~dp0df__run.bat" "96_cap" 40 "--df-pace=vrr --interp 3 --interp-start 1 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 2 --df-kernel-depth 2 --df-presenter --df-vrr-floor=60 --report 20 --run-sec 120 --metrics-frames"
call :guard "96_cap"
endlocal
exit /b 0

:guard
set "LABEL=%~1"
set "NEWEST="
for /f "delims=" %%F in ('dir /b /o-d "%DF_LOG%\%LABEL%_*.log" 2^>nul') do (
    if not defined NEWEST set "NEWEST=%DF_LOG%\%%F"
)
if defined NEWEST (
    findstr /c:"dynamic_frame 0.1.193" "%NEWEST%" >nul 2>&1
    if errorlevel 1 (
        echo.
        echo [df] WARNING: %NEWEST%
        echo [df]   does not say "dynamic_frame 0.1.193" - this run is INVALID.
        echo.
    )
    findstr /c:"consumer DEVICE LOST" "%NEWEST%" >nul 2>&1
    if not errorlevel 1 (
        echo.
        echo [df] WARNING: the consumer LOST the device in this run.
        echo [df]   next: df_95_lowvram.bat ^(--no-upsample --df-k-max=3^)
        echo.
    )
)
echo.
echo [df] next: run df_98_verify.bat  ^(it now also checks K_cap_* / I2^)
exit /b 0
