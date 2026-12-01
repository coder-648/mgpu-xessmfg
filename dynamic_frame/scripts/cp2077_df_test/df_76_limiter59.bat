@echo off
rem ===========================================================================
rem  df_76 : R30-A3c - in-game limiter 59 (just below the k=2 boundary)
rem
rem  Why: 59 fps is where the old deadband used to chatter (k=2 needs >= 58.2).
rem  AIMD must either take k=2 once (content 118) or stay at k=3 (content 120),
rem  and must NOT bounce between them.
rem
rem  PROCEDURE:
rem  1. in-game limiter = 59 fps BEFORE starting
rem  2. same route, do not alt-tab
rem
rem  Criteria (120 s):
rem  <= 1 switch, content >= 117 afterwards, no 2<->3 loop
rem ===========================================================================
setlocal EnableExtensions
call "%~dp0df__run.bat" "76_limiter59" 59 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-trace --run-sec 120 --metrics-frames"
call :guard "76_limiter59"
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
