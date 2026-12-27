@echo off
chcp 65001 >nul
setlocal EnableExtensions
rem ============================================================
rem  run_pbz_ceiling.bat -- PBZ (UE5) real-machine test launcher for CeilingSelector
rem
rem  Preconditions: PBZ launched from Steam, save loaded, DLSS SR + DLSS FG ON,
rem  in gameplay and foreground; bin\ and game dir deployed with latest build.
rem
rem  Usage: run_pbz_ceiling.bat [secs] [profile]
rem    secs    default 180
rem    profile default(ceiling+evidence) | baseline(ceiling off) |
rem            margin(proactive=margin) | off(proactive=off)
rem
rem  Output: logs\gamepbz_ceil_<profile>_<ts>\ (gamepbz_consumer.log + traces)
rem ============================================================
set "TEST=%~dp0"
set "SECS=%~1"
if "%SECS%"=="" set "SECS=180"
set "PROFILE=%~2"
if "%PROFILE%"=="" set "PROFILE=default"
set "TS=%DATE:~0,4%%DATE:~5,2%%DATE:~8,2%_%TIME:~0,2%%TIME:~3,2%%TIME:~6,2%"
set "TS=%TS: =0%"
set "MGPU_LOG_DIR=%TEST%logs\gamepbz_ceil_%PROFILE%_%TS%"
if not exist "%MGPU_LOG_DIR%" mkdir "%MGPU_LOG_DIR%"
set "MGPU_HOST_SECS=%SECS%"

rem ---- traces (all on, for calibration) ----
set "MGPU_PACING_TRACE=1"
set "MGPU_EVENT_TRACE=1"
set "MGPU_LIM_TRACE=1"
set "MGPU_FLIP_TRACE=1"

rem ---- profile ----
set "MGPU_K_CEILING=1"
if not defined MGPU_K_CEIL_PREWARM_MS set "MGPU_K_CEIL_PREWARM_MS=0"
set "MGPU_K_CEIL_PROACTIVE=evidence"
if /i "%PROFILE%"=="baseline" (
  set "MGPU_K_CEILING=0"
  set "MGPU_K_CEIL_PREWARM_MS=0"
)
if /i "%PROFILE%"=="margin" set "MGPU_K_CEIL_PROACTIVE=margin"
if /i "%PROFILE%"=="off"    set "MGPU_K_CEIL_PROACTIVE=off"

> "%MGPU_LOG_DIR%\env_ceil.txt" echo PROFILE=%PROFILE% SECS=%SECS% CEILING=%MGPU_K_CEILING% PREWARM_MS=%MGPU_K_CEIL_PREWARM_MS% PROACTIVE=%MGPU_K_CEIL_PROACTIVE% TRACE=1

echo ============================================================
echo  PBZ ceiling real-run : %SECS% s  profile=%PROFILE%
echo  log dir : %MGPU_LOG_DIR%
echo  keep PBZ foreground in gameplay (DLSS SR ON + DLSS FG ON)
echo ============================================================

if exist "%TEST%focus_pbz.ps1" start "" /min powershell -NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File "%TEST%focus_pbz.ps1" -Delay 2 -Total %SECS%
call "%TEST%cons_pbz.bat"

echo.
echo ==================== ceiling run done ====================
echo log dir: %MGPU_LOG_DIR%
dir /b "%MGPU_LOG_DIR%"
echo ========================================================
