@echo off
rem ===========================================================================
rem  df_62 : ROUND 11 - the estimator A/B run (9 groups, ~25 minutes).
rem
rem  What 0.1.11 changed (all three are about *resolution*, not sampling rate):
rem    probe  f = dpub / (t_last - t_first)      QPC us   (was: count / 350 ms)
rem    input  f = (n-1) / span over 16 frames    ms       (was: median of 1 ms)
rem    pframe f = 1/(dt_pub - wait) per frame    depth    (new source, src=4)
rem  This round is the acceptance for that change: every pair below differs
rem  ONLY in the estimator, so any delta is the estimator.
rem
rem  Pairs (new -> old):
rem    E1/E2  df_56 / df_57   55 fps fixed        (the worst case for the old ones)
rem    E3/E4  df_36 / df_55   50 fps, 8 s probe   (shipping config regression)
rem    E5/E6  df_38 / df_58   60->30->60 steps    (the dynamic case)
rem    E8/E9  df_43 / df_59   the driving wave    (same route both)
rem    E7     df_60           kd=0 must DISABLE pframe (the gate check)
rem
rem  Knobs: DF_DRYRUN=1 prints the plan; DF_SKIP_WAVE=1 skips the two wave groups.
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

echo.
echo ============================================================
echo  SITE A - one spot that holds 55 and 50. Do not move.
echo  The first two groups are the estimator worst case (55 fps).
echo ============================================================

call :step 56_est55              55 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --run-sec 180 --metrics-frames" "E1 NEW estimators - stay still; probe values should read ~55 constantly"
call :step 57_est55_legacy       55 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-rate-est median --df-no-pframe --run-sec 180 --metrics-frames" "E2 OLD estimators - same spot; expect 54.29/57.14 steps"

call :step 36_depth2             50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --run-sec 120 --metrics-frames" "E3 NEW - shipping config; compare K_k_switches with E4"
call :step 55_median_est         50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-rate-est median --df-no-pframe --run-sec 120 --metrics-frames" "E4 OLD - same spot, same length"

echo.
echo ============================================================
echo  SITE A - the two step groups. Both need the limiter changed
echo  by hand at ~60 s (to 30) and ~130 s (back to 60).
echo ============================================================

call :step 38_judge              60 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --run-sec 200 --metrics-frames" "E5 NEW - at ~60 s set 30, at ~130 s set 60 again"
call :step 58_step_legacy        60 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-rate-est median --df-no-pframe --run-sec 200 --metrics-frames" "E6 OLD - identical step timing"


if defined DF_SKIP_WAVE (
  echo.
  echo [df] DF_SKIP_WAVE is set - skipping the two wave groups ^(E8/E9^).
) else (
  echo.
  echo ============================================================
  echo  SITE B - the driving route. Both groups use it, same walk:
  echo  0-60 driving, 60-120 fighting, 120-180 driving.
  echo ============================================================
  call :step 43_f2_capped_wave     50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --run-sec 180 --metrics-frames" "E8 NEW - drive / fight / drive on the same route as E9"
  call :step 59_wave_legacy        50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-rate-est median --df-no-pframe --run-sec 180 --metrics-frames" "E9 OLD - identical route and timing"
)

echo.
echo ============================================================
echo  all groups done - collecting every log + metrics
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

call :step 60_pframe_nokd        50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --run-sec 120 --metrics-frames" "E7 depth 0 - K_f_free_frame_hz MUST stay 0 (the gate)"
