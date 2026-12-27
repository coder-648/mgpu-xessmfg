@echo off
setlocal EnableExtensions
chcp 65001 >nul
cd /d "%~dp0"

rem ============================================================
rem  run_long_2077.bat -- double-click runner for CP2077 long test
rem  flow: prod_2077.bat launches game -> consumer starts as soon
rem        as the game window appears -> run for SECS seconds ->
rem        archive logs + write long_summary.txt / long_events.txt
rem  usage: double-click (default 1200s) or: run_long_2077.bat 900
rem ============================================================

set "SECS=%~1"
if "%SECS%"=="" set "SECS=1200"

if not exist "%~dp0run_long_2077.py" (
  echo [FAIL] run_long_2077.py not found in %~dp0
  pause
  exit /b 1
)

set "PY="
if exist "G:\Python\Python310\python.exe" set "PY=G:\Python\Python310\python.exe"
if not defined PY (
  for /f "delims=" %%I in ('where python 2^>nul') do (
    if not defined PY set "PY=%%I"
  )
)
if not defined PY (
  echo [FAIL] python.exe not found. Install Python or set PY in this bat.
  pause
  exit /b 1
)

echo ============================================================
echo  CP2077 LONG TEST (default WGC lowlat + capture lane)
echo  python : %PY%
echo  seconds: %SECS%
echo  steps  : prod_2077.bat launches game -^> consumer starts when
echo           the game window appears -^> logs archived at the end
echo  while running:
echo    1) load save and enter the game world (4K DLAA, DLSS FG ON)
echo    2) switch menus (ESC / map / inventory / settings) and scenes
echo    3) Ctrl+Alt+Q exits the consumer early (graceful)
echo  logs   : %~dp0logs\game2077_long_^<timestamp^>\
echo ============================================================
echo.

"%PY%" -u "%~dp0run_long_2077.py" --seconds %SECS% --note "double_click_bat"
set "RC=%errorlevel%"
echo.
echo [DONE] rc=%RC%
if not "%RC%"=="0" (
  echo [WARN] non-zero exit; see log lines above and
  echo        %~dp0logs\game2077_long_*\orchestrator.log
)
echo Tell the agent the long-test run is finished.
pause
exit /b %RC%
