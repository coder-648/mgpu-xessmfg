@echo off
rem ===========================================================================
rem  df_67 : ROUND 14 - ONE CLICK collection after the 0.1.17 fixes (~16 min)
rem
rem  What this collects (docs/DATA_PLAN_2026-11-29.md section 2):
rem
rem    P1  df_65_dyn_normal   3 min  dynamic scene, normal policy  } PAIR: the
rem    P1  df_66_dyn_kcycle   3 min  same scene + forced 3<->4 cuts } switch cost
rem    P2  df_36_depth2       2 min  shipping baseline (regression)
rem    P3  df_38_judge        3.5min 60->30->60 step (optional, recommended)
rem    P5  df_44_quality55    3 min  quality ladder L1/L2 (optional, needs 0.1.17)
rem    P5  df_45_quality55_1x 3 min same with --df-allow-1x
rem
rem  Every group already carries --df-trace, so each metrics dir gets a
rem  trace.jsonl (per-publication timing: the only probe that separates the
rem  game's frame time from our wait).
rem
rem  BEFORE YOU START
rem    1. in-game: DLSS SR ON, DLSS Frame Generation ON, borderless, save loaded
rem    2. df_kill.bat   (no second consumer)
rem    3. df_00_preflight.bat must say preflight OK
rem    4. the exe must be 0.1.17 (V4 fix + probe events + K_intent_est_hz + trace);
rem       this script checks the first log line of every group and shouts if not
rem
rem  KNOBS
rem    set DF_SKIP_STEPS=1      skip P3
rem    set DF_SKIP_QUALITY=1    skip P5
rem    set DF_SKIP_PAIR=1       skip P1 (baseline only - rarely useful)
rem    set DF_DRYRUN=1          print the plan, start nothing
rem
rem  SCENE for P1/P5 (identical, or the subtraction is meaningless):
rem    0-60 s driving in the city; 60-120 s fight/crowd; 120-180 s drive back.
rem    Same save, same route, limiter 50. Do not touch quality.
rem  P3 needs the limiter changed by hand at ~60 s (to 30) and ~130 s (back 60).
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
echo  ROUND 14 - expected binary 0.1.17 (V4 fix + probe events +
echo  K_intent_est_hz + trace). Every group writes trace.jsonl.
echo ============================================================

if defined DF_SKIP_PAIR (
  echo [df] DF_SKIP_PAIR=1 - P1 skipped
) else (
  echo.
  echo ============================================================
  echo  SITE B - the driving route. This is the PAIR: run A then B,
  echo  SAME route, SAME walk, limiter 50 in both, do not move away.
  echo    A = normal policy       B = forced 3<->4 cuts (dev flag)
  echo ============================================================
  call :step 65_dyn_normal       50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 2000 --df-trace --run-sec 180 --metrics-frames" "P1-A drive/fight/drive - normal policy, stay on the route"
  call :step 66_dyn_kcycle       50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 2000 --df-force-k-cycle 3,4,4000 --df-trace --run-sec 180 --metrics-frames" "P1-B SAME route and walk; k flips 3<->4 every 4 s"
)

echo.
echo ============================================================
echo  SITE A - stand still at the spot that holds 50 fps.
echo ============================================================
call :step 36_depth2           50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-trace --run-sec 120 --metrics-frames" "P2 baseline - do not move; expect 0 k-switches"


if defined DF_SKIP_STEPS (
  echo.
  echo [df] DF_SKIP_STEPS=1 - P3 skipped
) else (
  call :step 38_judge          60 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-trace --run-sec 200 --metrics-frames" "P3 at ~60 s set the limiter to 30, at ~130 s back to 60; do NOT switch windows"
)

if defined DF_SKIP_QUALITY (
  echo.
  echo [df] DF_SKIP_QUALITY=1 - P5 skipped
) else (
  echo.
  echo ============================================================
  echo  SITE B - back to the route for the quality ladder (P5).
  echo  Expect "df ladder: L1/L2" in the log (0.1.17 makes it reachable).
  echo ============================================================
  call :step 44_quality55      50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-quality-min 55 --df-trace --run-sec 180 --metrics-frames" "P5-Q1 same walk; f_q=55 with 1x ILLEGAL (L2 gets clamped to k=2)"
  call :step 45_quality55_1x   50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-quality-min 55 --df-allow-1x --df-trace --run-sec 180 --metrics-frames" "P5-Q2 same walk; 1x allowed, so L2 really turns FG off"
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
echo.
echo ============================================================
echo  NEXT (in the repo, not here):
echo    python3 dynamic_frame/scripts/df_rate_check.py "COLLECT" --since STAMP
echo    python3 dynamic_frame/scripts/df_switch.py  --pair 65_DIR 66_DIR
echo    python3 tests/df_sandbox/replay_gate.py 65_DIR
echo ============================================================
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
rem version guard: check THIS group's own log says 0.1.17 (else trace/probe fields may be missing)
set "NEWEST="
for /f "delims=" %%F in ('dir /b /o-d "%DF_LOG%\%LABEL%_*.log" 2^>nul') do (
    if not defined NEWEST set "NEWEST=%DF_LOG%\%%F"
)
if defined NEWEST (
    findstr /c:"dynamic_frame 0.1.17" "%NEWEST%" >nul 2>&1
    if errorlevel 1 (
        echo.
        echo [df] WARNING: %NEWEST%
        echo [df]   does not say "dynamic_frame 0.1.17" - trace.jsonl may be empty
        echo [df]   and K_intent_est_hz / probe events may be missing.
        echo.
    )
)
exit /b 0
