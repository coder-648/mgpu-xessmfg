@echo off
rem ===========================================================================
rem  df_68 : ROUND 15 - quality-ladder acceptance after the 0.1.18 L2 fix (~10 min)
rem
rem  What changed in 0.1.18 (160_main.inc, constraint 5; docs/NEXT_SESSION sec.3):
rem    defect 1  L2 wants k=1, but k=1 is only legal with --df-allow-1x. The old
rem              code let L2 set 1 and the clamp `k<2 && !allow_1x -> 2` turned it
rem              into "2x of 30 fps": df_44 (Q1) hold3 98% -> 15.7%.
rem              Now the WHOLE ladder is skipped when 1x is not allowed.
rem    defect 2  L2 had no hysteresis: df_45 (Q2) toggled FG 45 times / 180 s.
rem              Now: enter after >=1 s of continuous fast motion AND >=3 s after
rem              the last change; leave after >=3 s of non-fast motion; in/out
rem              each lock 3 s.
rem
rem  This suite is exactly the three groups those two defects need:
rem    Q1  df_44_quality55      expect ONE "df ladder: skipped (1x not allowed)",
rem                             k stays 3, K_fg_off=0, K_k_switches does not grow
rem    Q2  df_45_quality55_1x   expect "df 1x:" <=2 per minute (count the lines),
rem                             "L2" and "L2 exit" paired
rem    R1  df_36_depth2         regression: 0 k-switches, hold3 >=98%
rem
rem  SITE B for Q1/Q2 is the driving route (same walk in both!); R1 is the spot
rem  that holds 50 fps standing still (site A).
rem
rem  BEFORE YOU START
rem    1. in-game: DLSS SR ON, DLSS Frame Generation ON, borderless, save loaded
rem    2. df_kill.bat   (no second consumer)
rem    3. df_00_preflight.bat must say preflight OK
rem    4. the exe must be 0.1.18; every group's first log line is checked and the
rem       suite shouts if it is not
rem
rem  KNOBS
rem    set DF_SKIP_Q2=1    skip the --df-allow-1x group (Q1 + R1 only, ~7 min)
rem    set DF_DRYRUN=1     print the plan, start nothing
rem
rem  ANALYSIS (repo side, after df_99_collect):
rem    findstr /c:"df ladder:" LOG   Q1: exactly one "skipped (1x not allowed)"
rem    findstr /c:"df 1x:" LOG       Q2: <=2 toggles per minute
rem    python3 dynamic_frame/scripts/df_switch.py COLLECT_DIR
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
echo  ROUND 15 - quality ladder acceptance, expected binary 0.1.18
echo  (L2 skipped when 1x is illegal + motion dwell / 3 s locks)
echo ============================================================

echo.
echo ============================================================
echo  SITE B - the driving route. Q1 and Q2 use the SAME walk:
echo  0-60 s city driving, 60-120 s fight/crowd, 120-180 s drive back.
echo  Limiter 50, f_q=55 -^> f=40, so the ladder fires on every decision.
echo ============================================================
call :step 44_quality55      50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-quality-min 55 --df-trace --run-sec 180 --metrics-frames" "Q1 same walk; 1x ILLEGAL -> the ladder must be skipped, k stays 3"

if defined DF_SKIP_Q2 (
  echo.
  echo [df] DF_SKIP_Q2=1 - Q2 skipped
) else (
  call :step 45_quality55_1x   50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-quality-min 55 --df-allow-1x --df-trace --run-sec 180 --metrics-frames" "Q2 same walk; 1x allowed -> count df 1x lines (<=2/min), L2 and L2 exit paired"
)

echo.
echo ============================================================
echo  SITE A - stand still at the spot that holds 50 fps.
echo ============================================================
call :step 36_depth2           50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-trace --run-sec 120 --metrics-frames" "R1 baseline - do not move; expect 0 k-switches and hold3 >=98%"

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
echo    findstr /c:"df ladder:" ^<log^>   Q1: one "skipped (1x not allowed)"
echo    findstr /c:"df 1x:" ^<log^>       Q2: <=2 toggles per minute
echo    python3 dynamic_frame/scripts/df_switch.py COLLECT_DIR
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
rem version guard: check THIS group's own log says 0.1.18 (the L2 fix)
set "NEWEST="
for /f "delims=" %%F in ('dir /b /o-d "%DF_LOG%\%LABEL%_*.log" 2^>nul') do (
    if not defined NEWEST set "NEWEST=%DF_LOG%\%%F"
)
if defined NEWEST (
    findstr /c:"dynamic_frame 0.1.18" "%NEWEST%" >nul 2>&1
    if errorlevel 1 (
        echo.
        echo [df] WARNING: %NEWEST%
        echo [df]   does not say "dynamic_frame 0.1.18" - the L2 fix is NOT in
        echo [df]   this binary; Q1/Q2 results would be the old 0.1.17 behavior.
        echo.
    )
)
exit /b 0
