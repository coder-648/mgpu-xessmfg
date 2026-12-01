@echo off
rem ===========================================================================
rem  R79 / 0.1.81 - LOW-VRAM A/B (120 s): no 4K MV/depth rebuild, k capped at 3x
rem
rem  Why: df_95 on 0.1.80 (04:28) killed the AMD card on the first tagged frame
rem  (local input copy hr=0x887A0005 = DEVICE_REMOVED), then kept presenting at
rem  ~1 s/frame for the whole run. The 0.1.75 log has the same failure, so it is
rem  NOT new in 0.1.80. --up-target render used to fall back to "output" because
rem  frames[].render_w carries the DLSSG OUTPUT size, so the 4K rebuild always ran.
rem
rem    --no-upsample   tag the producer's 2560x1440 MV/depth pair directly
rem    --df-k-max=3    at most 3x (the library's 4x buffers are bigger)
rem
rem  MANUAL: 0-30 gameplay / 30-60 menu / 60-90 gameplay / 90-120 menu
rem  Pass criterion: no "consumer DEVICE LOST" in the log; df_98_verify PASSes.
rem ===========================================================================
setlocal EnableExtensions
call "%~dp0df__run.bat" "95_lowvram" 40 "--df-pace=vrr --df-k-pin --interp 3 --interp-start 1 --unlock-mfg --mfg-model=keep2x --df-queue 1 --df-kernel-depth 2 --df-presenter --df-probe --df-probe-period-ms 8000 --probe-colour 240 --df-vrr-floor=60 --no-upsample --df-k-max=3 --df-trace --run-sec 120 --metrics-frames"
call :guard "95_lowvram"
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
        echo [df] WARNING: the device was lost even without the 4K rebuild.
        echo [df]   send this log - the trigger is not the upsample pass.
        echo.
    )
)
exit /b 0
