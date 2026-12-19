@echo off
rem ===========================================================================
rem  v0.1.130 - fill-the-panel mode (out_min = 1.00), 120 s.  A/B partner of
rem  df_97_vrrfill.bat: identical settings except k must fill C exactly.
rem
rem  What this run is for:
rem    * k is chosen by   w(k') <= k' * vblank      (out_min = 1.00), i.e. the
rem      frame work must fit inside the slot, so the gear is one step higher
rem      than in VRR mode whenever the game is engine limited.
rem    * acceptance is  k * f >= 1.00 * C, so a gear that cannot be fed at
rem      C/k is rejected outright.
rem    * use this only when you want "exactly 120 Hz, no VRR slack": expect a
rem      larger k (more interpolation) and a lower input rate.
rem
rem  MANUAL: same three scenes as df_97_vrrfill (DLAA / Quality / DLAA, 40 s each).
rem ===========================================================================
setlocal EnableExtensions
call "%~dp0df__run.bat" "97_fill120" 40 "--df-pace=vrr --df-fill-panel --interp 3 --interp-start 1 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 2 --df-kernel-depth 2 --df-presenter --df-vrr-floor=60 --report 20 --run-sec 120 --metrics-frames"
call :guard "97_fill120"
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
)
echo.
echo [df] what to look for:
echo [df]   DLAA  : k=4 expected (x3 is rejected because k*f must reach 120)
echo [df]   Quality: k=3 (not 2)
echo [df]   compare with df_97_vrrfill on the same scenes
echo.
echo [df] next: run df_98_verify.bat
exit /b 0
