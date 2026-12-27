@echo off
chcp 65001 >nul
setlocal EnableExtensions
cd /d "%~dp0"
rem ============================================================================
rem  start_wuchang_live.bat [game]
rem    2026-12-27 (producer autolaunch + process binding):
rem      * writes Wuchang mgpu_shim.ini (bus mode + FG tuning + MGPU_FG_SUP_AUTOLAUNCH=1
rem        + MGPU_FG_SUP_LAUNCHER=cons_wuchang_launch.bat) WITHOUT launching the game
rem      * you then start Wuchang from Steam (or pass "game" to launch it here);
rem        fakerFG/FgGovernor inside the game launches consumer supervisor itself
rem        (Job KILL_ON_JOB_CLOSE + game_pid binding) -> auto-exit when game exits.
rem      * no external supervisor window to manage / no manual consumer action.
rem    Logs: logs\instwuchang_live\cons\gamewuchang_consumer.log (supervisor)
rem          logs\instwuchang_live\cons\worker_*.log (workers)
rem          logs\instwuchang_live\prod\ (producer)
rem    Stop leftovers: stop_wuchang_live.bat
rem ============================================================================
set "TEST=%~dp0"
if "%TEST:~-1%"=="\" set "TEST=%TEST:~0,-1%"
call :ensure_scripts

rem ---- write Wuchang producer ini (autolaunch enabled; no game launch here) ----
set "MGPU_FG_BUS=1"
if not defined MGPU_FG_ON_QUIET_MS set "MGPU_FG_ON_QUIET_MS=600"
if not defined MGPU_FG_EVIDENCE_TIMEOUT_MS set "MGPU_FG_EVIDENCE_TIMEOUT_MS=1500"
if not defined MGPU_FG_OFF_GRACE_MS set "MGPU_FG_OFF_GRACE_MS=1500"
if not defined MGPU_FG_STANDBY_TEARDOWN_MS set "MGPU_FG_STANDBY_TEARDOWN_MS=20000"
set "MGPU_FG_SUP_AUTOLAUNCH=1"
set "MGPU_FG_SUP_LAUNCHER=%TEST%\cons_wuchang_launch.bat"
set "PROD_NO_LAUNCH=1"
if exist "%TEST%\prod_wuchang_inst.bat" call "%TEST%\prod_wuchang_inst.bat" live >nul 2>&1
if errorlevel 1 (
  echo [WARN] prod_wuchang_inst.bat failed - mgpu_shim.ini may not be updated
)
echo [OK] mgpu_shim.ini configured: producer will autolaunch consumer supervisor on game start.
echo      (Job binding: consumer supervisor/workers auto-exit when Wuchang exits.)
if /I "%~1"=="game" (
  if exist "F:\steam\steam.exe" start "" "F:\steam\steam.exe" -applaunch 2277560
  else echo [INFO] launch Wuchang from Steam now.
) else (
  echo [INFO] start Wuchang from Steam whenever ready - no consumer action needed.
)
exit /b 0

:ensure_scripts
for %%f in (cons_wuchang_launch.bat cons_wuchang.bat wuchang_tag_env.bat pbz_shim_ini.py prod_wuchang_inst.bat stop_wuchang_live.bat) do (
  if not exist "%TEST%\%%f" if exist "%TEST%\src\tools\perf\win\%%f" copy /y "%TEST%\src\tools\perf\win\%%f" "%TEST%\" >nul 2>&1
)
exit /b 0
