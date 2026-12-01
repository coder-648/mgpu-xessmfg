@echo off
rem ===========================================================================
rem  df_17 : ROUND 3 - one double-click for the whole suite (~26 minutes).
rem
rem  Seven groups. Between groups it pauses and asks you to change the in-game
rem  fps limiter; the game does NOT need to be restarted. Group 5 needs one
rem  extra action in the middle (change 40 -> 30 at ~60 s).
rem
rem    1) 40 / 3x                 control: integer grid, s = 3.000 vb
rem    2) 35 / 4x (no presenter)  Q1: non-integer s = 3.4286 vb
rem    3) 35 / C4                 Q1 control: backpressure pins input to 30 (s = 4.000)
rem    4) 30 / C4 trace           Q3/Q9: is the +-1 vb spill a phase slip?
rem    5) 40 -> 30 C4 trace       Q2: the switch transient, mid-trace
rem    6) 60 / C4 + probe         k=2 reference + cost
rem    7) 30 / C4 for 10 min      leak / slot_age drift
rem  Then it runs df_99 and collects everything into one folder.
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

call :step 01_40_3x            40 "--mode 3x --interp 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --run-sec 60" "nothing extra"
call :step 12_35_4x_nobp       35 "--mode 4x --interp 3 --unlock-mfg --mfg-model=keep2x --run-sec 90" "make sure the log says 'mode: fixed 4x'"
call :step 04_35_c4            35 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --run-sec 90" "input should be pulled to ~30 fps"
call :step 13_30_c4_trace      30 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --run-sec 30 --metrics-frames" "nothing extra"
call :step 14_step_40to30      40 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --run-sec 120 --metrics-frames" "CHANGE THE LIMITER TO 30 AT ~60 s"
call :step 09_60_c4_probe      60 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --df-probe --run-sec 120" "stay in a normal scene"
call :step 16_long_10min       30 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --run-sec 600" "leave the limiter alone for 10 min"

echo.
echo ============================================================
echo  all seven groups done - collecting every log + metrics
echo ============================================================
if defined DF_DRYRUN (
  echo [dry] would now run df_99_collect.bat
  endlocal
  exit /b 0
)
call "%~dp0df_99_collect.bat"
endlocal
exit /b 0

rem ---------------------------------------------------------------- one group
:step
set "LABEL=%~1"
set "FPS=%~2"
set "XARGS=%~3"
set "NOTE=%~4"
echo.
echo ============================================================
echo  NEXT GROUP : %LABEL%
echo  SET THE IN-GAME FPS LIMITER TO %FPS% fps NOW
echo  during the run : %NOTE%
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
