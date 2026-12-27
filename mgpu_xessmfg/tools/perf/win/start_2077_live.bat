@echo off
chcp 65001 >nul
setlocal EnableExtensions
cd /d "%~dp0"
rem ============================================================================
rem  start_2077_live.bat [game]
rem    2026-12-27 (producer autolaunch + process binding, same as Wuchang live):
rem      * writes CP2077 mgpu_shim.ini (bus mode + 2077 auto DMA env +
rem        MGPU_FG_SUP_AUTOLAUNCH=1 + MGPU_FG_SUP_LAUNCHER=cons_2077_launch.bat)
rem        WITHOUT launching the game
rem      * you then start Cyberpunk 2077 from Steam (or pass "game"); the
rem        in-game fakerFG/FgGovernor launches the consumer supervisor itself
rem        (Job KILL_ON_JOB_CLOSE + game_pid binding) -> auto-exit on game exit.
rem    Logs: logs\inst2077_live\cons\game2077_consumer.log (supervisor)
rem          logs\inst2077_live\cons\worker_*.log (workers)
rem          logs\inst2077_live\prod\ (producer)
rem    Stop leftovers: stop_2077_live.bat
rem ============================================================================
set "TEST=%~dp0"
if "%TEST:~-1%"=="\" set "TEST=%TEST:~0,-1%"
for %%f in (cons_2077_launch.bat cons_2077.bat prod_2077_live.bat pbz_shim_ini.py stop_2077_live.bat) do (
  if not exist "%TEST%\%%f" if exist "%TEST%\src\tools\perf\win\%%f" copy /y "%TEST%\src\tools\perf\win\%%f" "%TEST%\" >nul 2>&1
)
set "PROD_NO_LAUNCH=1"
if /I "%~1"=="game" set "PROD_NO_LAUNCH=0"
call "%TEST%\prod_2077_live.bat"
if errorlevel 1 (
  echo [WARN] prod_2077_live.bat failed - mgpu_shim.ini may not be updated
)
echo [OK] CP2077 mgpu_shim.ini configured: producer will autolaunch consumer supervisor on game start.
echo      (Job binding: consumer supervisor/workers auto-exit when CP2077 exits.)
if /I "%~1"=="game" (
  echo [INFO] Steam launch requested.
) else (
  echo [INFO] start Cyberpunk 2077 from Steam whenever ready - no consumer action needed.
)
exit /b 0
