@echo off
rem ===========================================================================
rem  df_63 : ROUND 12 - "is the pframe bug actually gone?" (7 groups, ~22 min)
rem
rem  What happened: 0.1.11 shipped per-frame free rate ON; the first real round
rem  (collect_20261129_052645) showed it overestimated ~2x (src=4 windows 84-100%
rem  were >1.2x probe, f_frame p50 95-104 vs probe 50-54), pushing k to 2:
rem  switches 0 -> 6..22. It is OFF by default now and has a hard per-sample gate.
rem
rem  This round is the verification, not an algorithm change:
rem    V1 df_56  55 fps, default     -> NO src=4, 0 switches (was 22)
rem    V2 df_57  55 fps, legacy      -> control (identical behaviour to V1 now)
rem    V3 df_36  50 fps, default     -> shipping baseline (was 6 switches)
rem    V4 df_55  50 fps, legacy      -> control
rem    V5 df_61  50 fps, --df-pframe -> the GATE: <=3 out-of-range samples, then
rem                                    "distrusting it for this session"
rem    V6 df_38  steps, default      -> never ran in R11; still needed
rem    V7 df_58  steps, legacy       -> control
rem
rem  Knobs: DF_DRYRUN=1 print only; DF_SKIP_STEPS=1 skip V6/V7 (~16 min).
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
echo  SITE A - one spot that holds both 55 and 50. Do not move.
echo ============================================================

call :step 56_est55              55 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --run-sec 180 --metrics-frames" "V1 limiter 55 - expect ZERO switches and no src=4 (was 22 switches)"
call :step 57_est55_legacy       55 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-rate-est median --df-no-pframe --run-sec 180 --metrics-frames" "V2 same spot - the two runs must now look the same in the k trace"

call :step 36_depth2             50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --run-sec 120 --metrics-frames" "V3 limiter 50 - shipping baseline (was 6 switches)"
call :step 55_median_est         50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-rate-est median --df-no-pframe --run-sec 120 --metrics-frames" "V4 same spot - control"
call :step 61_pframe_on          50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-pframe --run-sec 120 --metrics-frames" "V5 pframe forced ON - watch the log for 'distrusting it for this session'"

if defined DF_SKIP_STEPS (
  echo.
  echo [df] DF_SKIP_STEPS is set - skipping the two step groups ^(V6/V7^).
) else (
  echo.
  echo ============================================================
  echo  SITE A - steps. Change the limiter at ~60 s (to 30) and
  echo  ~130 s (back to 60) in BOTH groups, the same way.
  echo ============================================================
  call :step 38_judge              60 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --run-sec 200 --metrics-frames" "V6 limiter 60 - at ~60 s set 30, at ~130 s set 60"
  call :step 58_step_legacy        60 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-rate-est median --df-no-pframe --run-sec 200 --metrics-frames" "V7 identical step timing"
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
