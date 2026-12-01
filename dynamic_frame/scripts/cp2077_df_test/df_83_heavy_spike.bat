@echo off
rem ===========================================================================
rem  df_83 : R42-H3 - near-full GPU load, 8 s LOAD SPIKE and back
rem
rem  SETUP: heavy settings, cap OFF, stand still. At ~30 s turn the camera
rem         into a heavy vista for ~8 s, then turn back.
rem  WHY  : a spike must NOT change k (the 6 s confirm should absorb it);
rem         it should only cost a short content dip covered by repeats.
rem  PASS : <= 2 switches total; content < 0.90*C_eff for <= 3 s per event;
rem         no 3<->4 or 2<->3 oscillation afterwards.
rem ===========================================================================
setlocal EnableExtensions
call "%~dp0df__run.bat" "83_heavy_spike" "?" "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-trace --run-sec 120 --metrics-frames"
call :guard "83_heavy_spike"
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
