@echo off
setlocal EnableExtensions
chcp 65001 >nul
cd /d "%~dp0"

rem ============================================================
rem  run_long_2077_recreate.bat -- A/B: switch: recreate XeFG context
rem    (same libxess_fg instance, NO cold reload, port kept) + forced scene-cut
rem  usage: double-click (default 1200s) or: run_long_2077_recreate.bat 900
rem  logs: logs\game2077_long_TIMESTAMP\
rem    expect: "size change -- recreating OwnPresenter (XeFG model reset)"
rem            "presenter RECREATED ..."
rem            "scene-cut forced for next 2 batches after presenter recreate"
rem            NO "xfg cold reload" line
rem ============================================================

set "MGPU_OWN_RECREATE=1"
set "MGPU_XEFG_COLD_RELOAD=0"
echo [A/B] MGPU_OWN_RECREATE=%MGPU_OWN_RECREATE%  MGPU_XEFG_COLD_RELOAD=%MGPU_XEFG_COLD_RELOAD%
echo [A/B] flow: switch -^> recreate XeFG context (no cold reload) + forced scene-cut
echo.

if not exist "%~dp0run_long_2077.bat" (
  echo [FAIL] run_long_2077.bat not found in %~dp0
  pause
  exit /b 1
)
call "%~dp0run_long_2077.bat" %*
set "RC=%errorlevel%"
exit /b %RC%
