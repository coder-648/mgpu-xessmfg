@echo off
chcp 65001 >nul
setlocal EnableExtensions
cd /d "%~dp0"
rem ============================================================================
rem  start_pbz_live.bat [game]
rem    2026-12-27 (producer autolaunch + process binding, same as start_2077_live):
rem      * writes PBZ mgpu_shim.ini (bus mode + PBZ auto DMA env + UE5 SL compat
rem        + MGPU_FG_SUP_AUTOLAUNCH=1 + MGPU_FG_SUP_LAUNCHER=cons_pbz_launch.bat)
rem        WITHOUT launching the game
rem      * you then start PBZ from Steam (or pass "game"); the in-game
rem        fakerFG/FgGovernor launches the consumer supervisor itself
rem        (Job KILL_ON_JOB_CLOSE + game_pid binding) -> auto-exit on game exit.
rem    Logs: logs\instpbz_live\cons\gamepbz_consumer.log (supervisor)
rem          logs\instpbz_live\cons\worker_*.log (workers)
rem          logs\instpbz_live\prod\ (producer)
rem    Stop leftovers: stop_pbz_live.bat
rem ============================================================================
set "TEST=%~dp0"
if "%TEST:~-1%"=="\" set "TEST=%TEST:~0,-1%"
for %%f in (cons_pbz_launch.bat cons_pbz.bat prod_pbz_live.bat pbz_tag_env.bat pbz_shim_ini.py stop_pbz_live.bat) do (
  if not exist "%TEST%\%%f" if exist "%TEST%\src\tools\perf\win\%%f" copy /y "%TEST%\src\tools\perf\win\%%f" "%TEST%\" >nul 2>&1
)
set "PROD_NO_LAUNCH=1"
if /I "%~1"=="game" set "PROD_NO_LAUNCH=0"
call "%TEST%\prod_pbz_live.bat"
if errorlevel 1 (
  echo [WARN] prod_pbz_live.bat failed - mgpu_shim.ini may not be updated
)
echo [OK] PBZ mgpu_shim.ini configured: producer will autolaunch consumer supervisor on game start.
echo      (Job binding: consumer supervisor/workers auto-exit when PBZ exits.)
if /I "%~1"=="game" (
  echo [INFO] Steam launch requested.
) else (
  echo [INFO] start PBZ from Steam whenever ready - no consumer action needed.
)
exit /b 0
