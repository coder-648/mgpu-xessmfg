@echo off
chcp 65001 >nul
setlocal EnableExtensions
cd /d "%~dp0"
rem ============================================================================
rem  start_khazan_live.bat [game]
rem    2026-12-27 (producer autolaunch + process binding, same as start_pbz_live):
rem      * writes Khazan mgpu_shim.ini (bus mode + Khazan auto DMA env + UE4 SL
rem        compat + MGPU_FG_SUP_AUTOLAUNCH=1 + MGPU_FG_SUP_LAUNCHER=cons_khazan_launch.bat)
rem        WITHOUT launching the game
rem      * then start Khazan yourself (KZ.exe or BBQ-Win64-Shipping.exe, or pass
rem        "game"); the in-game fakerFG/FgGovernor launches the consumer
rem        supervisor itself (Job KILL_ON_JOB_CLOSE + game_pid binding)
rem        -> auto-exit on game exit.
rem    Logs: logs\instkhazan_live\cons\gamekhazan_consumer.log (supervisor)
rem          logs\instkhazan_live\cons\worker_*.log (workers)
rem          logs\instkhazan_live\prod\ (producer)
rem    Stop leftovers: stop_khazan_live.bat
rem ============================================================================
set "TEST=%~dp0"
if "%TEST:~-1%"=="\" set "TEST=%TEST:~0,-1%"
for %%f in (cons_khazan_launch.bat cons_khazan.bat prod_khazan_live.bat khazan_tag_env.bat pbz_shim_ini.py stop_khazan_live.bat) do (
  if not exist "%TEST%\%%f" if exist "%TEST%\src\tools\perf\win\%%f" copy /y "%TEST%\src\tools\perf\win\%%f" "%TEST%\" >nul 2>&1
)
set "PROD_NO_LAUNCH=1"
if /I "%~1"=="game" set "PROD_NO_LAUNCH=0"
call "%TEST%\prod_khazan_live.bat"
if errorlevel 1 (
  echo [WARN] prod_khazan_live.bat failed - mgpu_shim.ini may not be updated
)
echo [OK] Khazan mgpu_shim.ini configured: producer will autolaunch consumer supervisor on game start.
echo      ^(Job binding: consumer supervisor/workers auto-exit when Khazan exits.^)
if /I "%~1"=="game" (
  echo [INFO] Khazan launch requested.
) else (
  echo [INFO] start Khazan whenever ready ^(KZ.exe or BBQ-Win64-Shipping.exe^) - no consumer action needed.
)
exit /b 0
