@echo off
rem ===========================================================================
rem  df_54 : ROUND 10 - the complete acceptance run (18 groups, ~50 minutes).
rem
rem  Every group below also exists as its own double-clickable script; this file
rem  only fixes the ORDER and the scene switches. For the criteria of each group
rem  read its own header (or docs/RUN_PLAN_ROUND10_2026-11-28.md section 3).
rem
rem  Order = same place first (A), then the driving route (B), then the light spot
rem  (C). Only two scene changes in the whole round.
rem
rem    1-6   R  regression on v3.10 (depth curve, steps, ceiling, 1x)
rem    7-9   D  the candidate shipping defaults + the latency budget
rem   10     B  beat-first at the one limiter where 10 repeats is exact
rem   11-12  F  the wave (free, then 50) with an 8 s probe
rem   13-14  Q  the quality ladder, first ever run (L1/L2)
rem   15-17  E  vblank anchor / 120 fps input must not go 1x / free-rate 1x
rem   18     E  10 minute soak
rem
rem  Knobs:
rem    set DF_DRYRUN=1        print the plan only, start nothing
rem    set DF_SKIP_LONG=1     skip group 18 (the 10 minute soak)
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
echo  SITE A - stand at the saved spot (stable at 50 fps). Do not move.
echo  Groups 1-10 run from here, so set the limiter only when asked.
echo ============================================================

rem ---- R: the depth curve and the steps, on v3.10 -----------------------------
call :step 33_best_config        50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 30000 --run-sec 120 --metrics-frames" "R1 depth 0 - stay still for the next two groups"
call :step 36_depth2             50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 30000 --run-sec 120 --metrics-frames" "R2 depth 2 - SAME SPOT, the reference for everything else"
call :step 37_depth3             50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 3 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 30000 --run-sec 120 --metrics-frames" "R3 depth 3 - SAME SPOT again"
call :step 38_judge              60 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --run-sec 200 --metrics-frames" "R4 - at ~60 s set the limiter to 30, at ~130 s back to 60"
call :step 34_ceiling            25 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 15000 --run-sec 120" "R5 - limiter 25 and make the scene heavy (combat)"
call :step 35_1x_test           120 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 30000 --df-force-1x --run-sec 60" "R6 - limiter 120; the picture will stutter, that is the point"

rem ---- D: shipping defaults + latency budget ---------------------------------
call :step 46_defaults_on        50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --run-sec 120 --metrics-frames" "D1 - limiter back to 50; compare with R2"
call :step 47_budget70           50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-latency-budget-ms 70 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --run-sec 120 --metrics-frames" "D2 - same spot; the budget must solve kd=2 by itself"
call :step 48_budget50           50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-latency-budget-ms 50 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --run-sec 120 --metrics-frames" "D3 - same spot; kd=1, watch hold3 and bp_timeout"

rem ---- B: beat-first, the one case where 10 repeats is exact ------------------
call :step 49_beat10             55 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-beat-max 10 --run-sec 150 --metrics-frames" "B1 - limiter 55 (not 50); drive slowly and judge with your eyes"


echo.
echo ============================================================
echo  SITE B - the driving route. Both F and Q groups use it.
echo  Inside each 180 s run: 0-60 driving, 60-120 fighting,
echo  120-180 driving again. Same route for all four groups.
echo ============================================================

rem ---- F: the wave -----------------------------------------------------------
call :step 42_f1_free_wave      "?" "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --run-sec 180 --metrics-frames" "F1 - REMOVE the fps limiter (unlimited), then drive / fight / drive"
call :step 43_f2_capped_wave     50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --run-sec 180 --metrics-frames" "F2 - limiter 50, SAME route and same walk"

rem ---- Q: the quality ladder -------------------------------------------------
call :step 44_quality55          50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-quality-min 55 --run-sec 180 --metrics-frames" "Q1 - same route; f_q=55 with 1x ILLEGAL (watch for L2 clamped to k=2)"
call :step 45_quality55_1x       50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-quality-min 55 --df-allow-1x --run-sec 180 --metrics-frames" "Q2 - same route; 1x now allowed, so L2 can really turn FG off"

echo.
echo ============================================================
echo  SITE C - a light spot that can exceed 126 fps (E4 needs it).
echo ============================================================

rem ---- E: edges --------------------------------------------------------------
call :step 51_vblank             50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-vblank --run-sec 120 --metrics-frames" "E2 - site A again if you prefer; limiter 50"
call :step 52_input120          120 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-allow-1x --run-sec 120 --metrics-frames" "E3 - limiter 120: FG must NOT be turned off"
call :step 53_free_allow1x      "?" "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-allow-1x --run-sec 120 --metrics-frames" "E4 - site C, limiter OFF; the spot must exceed 126 fps for 1x to fire"

if defined DF_SKIP_LONG (
  echo.
  echo [df] DF_SKIP_LONG is set - skipping the 10 minute soak ^(group 18^).
) else (
  call :step 50_longrun10        50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --run-sec 600" "E1 - 10 minutes: leave the game alone, note private bytes at 0/5/10 min"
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
