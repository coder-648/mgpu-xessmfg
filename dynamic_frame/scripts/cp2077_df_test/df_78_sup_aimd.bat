@echo off
rem ===========================================================================
rem  df_78 : R30-A2b - supervisor A/B, half B (AIMD, default)
rem
rem  Why: the AIMD arm of the A/B. Expect the same content as df_77 with
rem  fewer switches (shadow mode predicted 1 vs 1-3 over ~2 minutes).
rem
rem  PROCEDURE:
rem  1. in-game limiter = 60 fps (or off) BEFORE starting
rem  2. same route and same walk as df_77, do not change the limiter
rem
rem  Criteria (120 s):
rem  switches <= df_77; content mean >= df_77
rem  bound_by only aimd_up / aimd_down (never capability)
rem ===========================================================================
setlocal EnableExtensions
call "%~dp0df__run.bat" "78_sup_aimd" 60 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-trace --run-sec 120 --metrics-frames"
call :guard "78_sup_aimd"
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
