@echo off
rem ===========================================================================
rem  df_84 : R42-H4 - load tuned so the card can JUST reach ~110-120 fps
rem
rem  SETUP: heavy enough that the game runs 50-60 fps uncapped (1080p RT,
rem         or 1440p with DLSS Quality). Cap OFF.
rem  WHY  : the hardest case for the credit: our 1.02 x C/k (61.2 at k=2) may
rem         exceed what the GPU can do, so the game and the credit race.
rem  PASS : no 2<->3 flip-flop; if the card only does ~55 the answer must be
rem         k=3 at content 120, and it must stay there.
rem ===========================================================================
setlocal EnableExtensions
call "%~dp0df__run.bat" "84_heavy_near120" "?" "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-trace --run-sec 120 --metrics-frames"
call :guard "84_heavy_near120"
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
