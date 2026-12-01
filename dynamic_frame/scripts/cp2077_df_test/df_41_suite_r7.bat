@echo off
rem ===========================================================================
rem  df_41 : ROUND 7 - one double-click for the complete v3.8 test (~18 minutes).
rem
rem  Why a new round: the controller changed seven times since the round-6 data
rem  (v3.2 -> v3.8: A3.1/A3.2, A16, A7 dead zone, A1+A2 output-side judge,
rem  A5 per-step memory, A6 tick anchoring, A4/A8/A9-A13). So this round is a
rem  NEW BASELINE, not a continuation - do not compare its absolute numbers with
rem  round 6, only the per-group deltas inside this round.
rem
rem  Eight groups, in an order that only changes the limiter when it has to:
rem
rem    1) T1  50 fps, depth 0       baseline; df_smooth slip must drop to ~0.1-0.5/s (A6)
rem    2) T2  50 fps, depth 2       the depth-2 win must still hold
rem    3) T3  50 fps, depth 3       expected to lose to T2 again
rem    4) T6  25 fps                honest ceiling + S3 (no judge ping-pong)
rem    5) T4  90 fps, --df-force-1x 1x path (fg off stays off)
rem    6) T7  60 -> 30 -> 60        judge: two legitimate steps, silent
rem    7) B1  60 -> 40              A7 dead zone must HOLD (k stays 3)
rem    8) B2  60 -> 35              A7 dead zone must RELEASE (k -> 4)
rem
rem  Groups 1,2,3,6 write frames.jsonl (smoothness); the rest do not.
rem  At the end it runs df_99 and collects everything into one folder.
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

rem ---- T1-T3: the depth curve, SAME PLACE, do not move -----------------------
call :step 33_best_config      50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 30000 --run-sec 120 --metrics-frames" "T1 baseline - nothing extra, stay in the same spot for the next two groups"
call :step 36_depth2           50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 30000 --run-sec 120 --metrics-frames" "T2 depth 2 - SAME PLACE as T1, do not move"
call :step 37_depth3           50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 3 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 30000 --run-sec 120 --metrics-frames" "T3 depth 3 - SAME PLACE again"

rem ---- T6: the honest ceiling, 25 fps ---------------------------------------
call :step 34_ceiling          25 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 15000 --run-sec 120" "T6 heavy scene - k=4, expect the ceiling line, no k_revert"

rem ---- T4: the 1x path ------------------------------------------------------
call :step 35_1x_test          90 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 30000 --df-force-1x --run-sec 60" "T4 1x - the picture will stutter, that is expected; check fg_off stays 1"

rem ---- T7: two legitimate steps ---------------------------------------------
call :step 38_judge            60 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --run-sec 200 --metrics-frames" "T7 - at ~60 s change the limiter to 30, at ~130 s change it back to 60"

rem ---- B1/B2: the dead zone, both sides -------------------------------------
call :step 39_step_60to40      60 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 15000 --run-sec 150" "B1 - at ~60 s change the limiter to 40; k must STAY 3 (log: k=3 closed=4)"
call :step 40_step_60to35      60 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 15000 --run-sec 150" "B2 - at ~60 s change the limiter to 35; k must go to 4 and stay"

echo.
echo ============================================================
echo  all eight groups done - collecting every log + metrics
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
