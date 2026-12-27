@echo off
rem ============================================================================
rem  mgpu_launch.bat -- auto-started by fakerFG / FgGovernor (do NOT run manually)
rem  %1 = game process id (passed by fakerFG); all other settings come from
rem  mgpu_shim.ini in this same directory.
rem ============================================================================
setlocal
if not "%~1"=="" set "MGPU_FG_GAME_PID=%~1"
if not defined MGPU_FG_SUP_BOUND set "MGPU_FG_SUP_BOUND=1"
if not defined MGPU_FG_SUP_EARLY set "MGPU_FG_SUP_EARLY=1"
"%~dp0mgpu_vrr_host.exe"
exit /b %errorlevel%
