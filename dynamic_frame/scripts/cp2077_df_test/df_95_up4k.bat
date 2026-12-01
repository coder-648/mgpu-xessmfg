@echo off
rem ===========================================================================
rem  R79 / 0.1.81 - REPRODUCE (60 s): force the 4K MV/depth rebuild back on.
rem
rem  df_95 on 0.1.80 rebuilt MV/depth at 3840x2160 (because --up-target render
rem  fell back to the DLSSG OUTPUT size in frames[].render_w). That is exactly
rem  when the AMD device went away. 0.1.81 makes --up-target render use the
rem  stream size, so the rebuild is skipped by default; this script forces
rem  --up-target output to confirm the causality.
rem
rem  Expected when the hypothesis holds:
rem    [lock] --upsample: reconstruction targets 3840x2160
rem    [xefg error] Failed to allocate memory for a copy of BACKBUFFER
rem    [lock] consumer DEVICE LOST at local input copy: hr=0x887A0005 ...
rem  and 0.1.81 stops the run right there instead of producing 60 s of garbage.
rem
rem  If this run does NOT lose the device, the 4K rebuild is not the trigger.
rem ===========================================================================
setlocal EnableExtensions
call "%~dp0df__run.bat" "95_up4k" 40 "--df-pace=vrr --df-k-pin --interp 3 --interp-start 1 --unlock-mfg --mfg-model=keep2x --up-target output --df-queue 1 --df-kernel-depth 2 --df-presenter --df-probe --df-probe-period-ms 8000 --probe-colour 240 --df-vrr-floor=60 --df-trace --run-sec 60 --metrics-frames"
call :guard "95_up4k"
endlocal
exit /b 0

:guard
set "LABEL=%~1"
set "NEWEST="
for /f "delims=" %%F in ('dir /b /o-d "%DF_LOG%\%LABEL%_*.log" 2^>nul') do (
    if not defined NEWEST set "NEWEST=%DF_LOG%\%%F"
)
if defined NEWEST (
    findstr /c:"consumer DEVICE LOST" "%NEWEST%" >nul 2>&1
    if not errorlevel 1 (
        echo.
        echo [df] REPRODUCED: the 4K MV/depth rebuild kills the AMD device.
        echo [df]   keep --up-target render (0.1.81 default) or --no-upsample.
        echo.
    ) else (
        echo.
        echo [df] NOT reproduced: no DEVICE LOST with --up-target output.
        echo [df]   the 4K rebuild is not the trigger - send this log.
        echo.
    )
)
exit /b 0
