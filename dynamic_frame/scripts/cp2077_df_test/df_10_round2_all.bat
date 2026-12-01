@echo off
rem ===========================================================================
rem  df_10 : ROUND 2 - the whole metric sequence in one double-click.
rem
rem  Six groups, ~11 minutes. Between groups it pauses and asks you to change
rem  the in-game fps limiter; the game does NOT need to be restarted.
rem
rem    1) 40 / 3x           steady state   q_meas~0, alt=0, budget=0
rem    2) 60 / C4           k decision + cost ceiling (intent may be 0 on CP2077)
rem    3) 30 / C4           k=4 (120/30 divides exactly -> q_meas should be 0)
rem    4) 50 / 3x           backpressure pulls the input toward 40
rem    5) 60 / C4 + probe   releases backpressure; the only way to see the free rate
rem    6) 40 / 3x trace     30 s with --metrics-frames (per-batch trace)
rem  Then it runs df_99 and collects everything.
rem
rem  Set DF_DRYRUN=1 to print the plan without running anything.
rem ===========================================================================
setlocal EnableExtensions
call "%~dp0df__env.bat"
if defined DF_DRYRUN echo [dry] preflight rc=%DF_RC% ^(ignored in dry-run^)
if not defined DF_DRYRUN if not "%DF_RC%"=="0" (
  echo.
  echo [df] preflight FAILED - fix the line^(s^) above, then run this again.
  echo.
  pause
  exit /b 1
)

call :step 01_40_3x        40 "--mode 3x --interp 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --run-sec 120"
call :step 06_60_c4        60 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --run-sec 120"
call :step 03_30_c4        30 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --run-sec 120"
call :step 02_50_3x        50 "--mode 3x --interp 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --run-sec 120"
call :step 09_60_c4_probe  60 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --df-probe --run-sec 120"
call :step 08_40_3x_trace  40 "--mode 3x --interp 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --run-sec 30 --metrics-frames"

echo.
echo ============================================================
echo  all six groups done - collecting every log + metrics
echo ============================================================
call "%~dp0df_99_collect.bat"
endlocal
exit /b 0

rem ---------------------------------------------------------------- one group
:step
set "LABEL=%~1"
set "FPS=%~2"
set "XARGS=%~3"
echo.
echo ============================================================
echo  NEXT GROUP : %LABEL%
echo  SET THE IN-GAME FPS LIMITER TO %FPS% fps NOW
echo  ^(pause ^/ open the menu, change it, come back here^)
echo.
echo  then press any key to start the measurement
echo ============================================================
if defined DF_DRYRUN (
  echo [dry] would run: dynamic_frame.exe --game Cyberpunk2077.exe %CAPTURE% %XARGS%
  exit /b 0
)
pause >nul
call "%~dp0df__run.bat" "%LABEL%" %FPS% "%XARGS%"
exit /b 0
