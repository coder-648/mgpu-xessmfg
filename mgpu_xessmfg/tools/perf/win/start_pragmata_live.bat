@echo off
chcp 65001 >nul
setlocal EnableExtensions
cd /d "%~dp0"
rem ============================================================================
rem  start_pragmata_live.bat [game]
rem    2026-12-27 (producer autolaunch + process binding, same as start_khazan_live):
rem      * writes PRAGMATA mgpu_shim.ini to BOTH E:\PRAGMATA\ and
rem        E:\PRAGMATA\_storage_\ (RE Engine reads files from _storage_):
rem        bus mode + PRAGMATA auto DMA env + SL tag-lane compat + autolaunch.
rem      * you then start PRAGMATA (PRAGMATA.exe or pass "game"); the in-game
rem        fakerFG/FgGovernor launches the consumer supervisor itself
rem        (Job KILL_ON_JOB_CLOSE + game_pid binding) -> auto-exit on game exit.
rem    Logs: logs\instpragmata_live\cons\gamepragmata_consumer.log (supervisor)
rem          logs\instpragmata_live\cons\worker_*.log (workers)
rem          logs\instpragmata_live\prod\ (producer)
rem    Stop leftovers: stop_pragmata_live.bat
rem ============================================================================
set "TEST=%~dp0"
if "%TEST:~-1%"=="\" set "TEST=%TEST:~0,-1%"
for %%f in (cons_pragmata_launch.bat cons_pragmata.bat prod_pragmata_live.bat pragmata_tag_env.bat pbz_shim_ini.py stop_pragmata_live.bat) do (
  if not exist "%TEST%\%%f" if exist "%TEST%\src\tools\perf\win\%%f" copy /y "%TEST%\src\tools\perf\win\%%f" "%TEST%\" >nul 2>&1
)
set "PROD_NO_LAUNCH=1"
if /I "%~1"=="game" set "PROD_NO_LAUNCH=0"
call "%TEST%\prod_pragmata_live.bat"
if errorlevel 1 (
  echo [WARN] prod_pragmata_live.bat failed - mgpu_shim.ini may not be updated
)
echo [OK] PRAGMATA mgpu_shim.ini configured ^(root + _storage_^): producer will autolaunch consumer supervisor on game start.
echo      ^(Job binding: consumer supervisor/workers auto-exit when PRAGMATA exits.^)
if /I "%~1"=="game" (
  echo [INFO] PRAGMATA launch requested.
) else (
  echo [INFO] start PRAGMATA whenever ready ^(PRAGMATA.exe^) - no consumer action needed.
)
exit /b 0
