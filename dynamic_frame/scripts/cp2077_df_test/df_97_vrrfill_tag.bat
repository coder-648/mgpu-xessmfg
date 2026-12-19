@echo off
rem ===========================================================================
rem  v0.1.130 - VRR output mode (out_min = 0.85), 120 s.
rem
rem  What this run is for:
rem    * k is chosen by   w(k') <= k' * vblank / out_min   (out_min = 0.85),
rem      i.e. the output only has to stay >= 85% of the panel; VRR absorbs the
rem      remaining 15% (and the frame-to-frame jitter).
rem    * the acceptance check is  k * f >= out_min * C  (output based), NOT
rem      "f >= 0.98 * C/k". A gear that cannot feed the target is therefore
rem      still accepted as long as the OUTPUT is close enough.
rem    * this is the mode meant for DLAA (~36-40 fps input -> x3, output 108-120)
rem      and for Quality (~55 fps input -> x2, output ~110).
rem
rem  MANUAL (please do it in this order, 40 s each):
rem      1) DLAA          -> expect x3 and it stays there
rem      2) Quality       -> expect x2 (one attempt at most)
rem      3) back to DLAA  -> expect x3 again
rem  Afterwards run df_98_verify.bat.
rem ===========================================================================
setlocal EnableExtensions
call "%~dp0df__run.bat" "97_vrrfill_tag" 40 "--df-pace=vrr --df-out-min=0.85 --interp 3 --interp-start 1 --unlock-mfg --mfg-model=port --up-target render --df-queue 2 --df-kernel-depth 2 --fg-debug-tag-interp --df-presenter --df-vrr-floor=60 --report 20 --run-sec 120 --metrics-frames"
call :guard "97_vrrfill_tag"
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
echo [df] what to look for (0.1.137 log format - w is the ONLY criterion):
echo [df]   "df k: hold k=3 (w=24.8ms b2=19.6 out=120.0 kopt=3 mode=3 8/8 ..)"  DLAA stays x3
echo [df]   Quality: ONE change, then stable -
echo [df]     if w(2) <= 19.6 ms -> "df k: 3 -> 2 (cap: w=18.x b2=19.6)" and it stays x2
echo [df]     else                -> no change at all (stays x3)
echo [df]   there is no "down verified" / "down-revert" / "trial-down" any more
echo [df]   K_k_switches <= 2-3 per 120 s; K_df_c_ms = w, K_df_out_hz = panel-side only
echo.
echo [df] next: run df_98_verify.bat
exit /b 0
