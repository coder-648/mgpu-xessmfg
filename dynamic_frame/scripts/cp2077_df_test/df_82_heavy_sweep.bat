@echo off
rem ===========================================================================
rem  df_82 : R42-H2 - near-full GPU load, input rate DRIFTS (the natural scan)
rem
rem  SETUP: same heavy settings, cap OFF; drive ONE fixed route through the
rem         city so the input rate drifts (expect 60 -> 40 -> 30 -> 45).
rem  WHY  : this is a free sweep of "input rate -> k" under real GPU pressure.
rem  PASS : <= 3 switches, monotone (no A->B->A within 10 s); content back to
rem         >= 0.90*C_eff within 3 s after each change; bound_by only aimd_*.
rem ===========================================================================
setlocal EnableExtensions
call "%~dp0df__run.bat" "82_heavy_sweep" "?" "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-trace --run-sec 180 --metrics-frames"
call :guard "82_heavy_sweep"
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
