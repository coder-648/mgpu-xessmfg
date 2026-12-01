@echo off
rem ===========================================================================
rem  R78 / 0.1.8x - FAULT drill, 45 s: clamp the Present threshold to 50 ms so a
rem  normal long frame triggers the fault path on purpose.
rem
rem  MANUAL: just play for 45 s (no menu needed).
rem
rem  The log must show (once):
rem    XeFG FAULT: Present took ... ms ... forcing 1X, no retry until restart
rem    df FSM RUN -> FAULT (...) -> 1X passthrough
rem  and --df-fault-retry=3000 must bring it back:
rem    df FSM FAULT -> ARMED -> RUN
rem  There must NOT be a stream of "pres=1000" HITCH lines.
rem  df_98_verify.bat: K_fault_enters>=1, K_pair_work=0 while in FAULT.
rem  Never use these two flags for a normal measurement run.
rem ===========================================================================
setlocal EnableExtensions
call "%~dp0df__run.bat" "97_fault_drill" 40 "--df-pace=vrr --df-k-pin --interp 3 --interp-start 1 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-probe --df-probe-period-ms 8000 --probe-colour 240 --df-vrr-floor=60 --df-fault-present-ms=50 --df-fault-retry=3000 --df-trace --run-sec 45 --metrics-frames"
call :guard "97_fault_drill"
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
    findstr /c:"XeFG FAULT: Present took" "%NEWEST%" >nul 2>&1
    if errorlevel 1 (
        echo.
        echo [df] NOTE: no "XeFG FAULT" line in this run - the drill did not trigger
        echo [df]       (Present never exceeded 50 ms). Not a failure, just no data.
        echo.
    )
)
exit /b 0
