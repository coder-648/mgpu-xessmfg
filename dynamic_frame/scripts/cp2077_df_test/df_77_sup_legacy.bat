@echo off
rem ===========================================================================
rem  df_77 : R30-A2a - supervisor A/B, half A (legacy f_cap path)
rem
rem  Why: 0.1.31 replaced the decision core with AIMD. This is the control arm:
rem  same binary, --df-supervisor=legacy restores f_cap -> deadband.
rem  Run df_78 right after it on the SAME route and the same limiter.
rem
rem  PROCEDURE:
rem  1. in-game limiter = 60 fps (or off) BEFORE starting
rem  2. same route and same walk as df_78, do not change the limiter
rem
rem  Criteria (120 s):
rem  note switches and bound_by=capability
rem  content mean is the baseline for df_78
rem ===========================================================================
setlocal EnableExtensions
call "%~dp0df__run.bat" "77_sup_legacy" 60 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-trace --run-sec 120 --metrics-frames --df-supervisor=legacy"
call :guard "77_sup_legacy"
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
