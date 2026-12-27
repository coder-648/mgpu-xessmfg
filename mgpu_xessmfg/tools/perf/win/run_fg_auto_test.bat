@echo off
setlocal EnableExtensions
rem ============================================================================
rem  run_fg_auto_test.bat -- reproduction bench: PRODUCER-SIDE autolaunching
rem    harness (fakerFG/FgGovernor) autolaunches cons_fg_auto.bat via
rem    MGPU_FG_SUP_AUTOLAUNCH=1 + MGPU_FG_SUP_LAUNCHER; S is bound to harness pid
rem    and must auto-exit when harness is killed.
rem ============================================================================
set "TEST=%~dp0"
if "%TEST:~-1%"=="\" set "TEST=%TEST:~0,-1%"
set "P_LOG=%TEST%\logs\fg_auto_prod"
set "C_LOG=%TEST%\logs\fg_auto_cons"
if exist "%P_LOG%" rmdir /s /q "%P_LOG%"
if exist "%C_LOG%" rmdir /s /q "%C_LOG%"
mkdir "%P_LOG%" >nul 2>&1
mkdir "%C_LOG%" >nul 2>&1
if not defined FG_AUTO_SCRIPT set "FG_AUTO_SCRIPT=off:8000,on:30000"
if not defined FG_AUTO_RUN_SECS set "FG_AUTO_RUN_SECS=16"
if not defined FG_AUTO_EXIT_WAIT set "FG_AUTO_EXIT_WAIT=6"
if not defined FG_AUTO_FRAMES set "FG_AUTO_FRAMES=1200"
taskkill /F /IM mgpu_vrr_host.exe >nul 2>&1
taskkill /F /IM fr_harness.exe >nul 2>&1
ping -n 2 127.0.0.1 >nul

set "MGPU_LOG_DIR=%P_LOG%"
set "MGPU_RECORD_COPY=1"
set "MGPU_COLOUR_POST_PRESENT=1"
set "MGPU_FR_CODEC=1"
set "MGPU_PACE=1"
set "MGPU_CREDIT=0"
set "MGPU_XM_SLOTS=16"
set "MGPU_PF_THREAD=1"
set "MGPU_HARNESS_NODATA=1"
set "MGPU_HARNESS_PATTERN=1"
set "HARNESS_FG_SCRIPT=%FG_AUTO_SCRIPT%"
set "HARNESS_HZ=30"
set "HARNESS_PRESENT_SYNC=0"
set "HARNESS_STAGE_TRACE=%P_LOG%\stages.log"
set "MGPU_PSTAGE=%P_LOG%\pstage.log"
set "MGPU_FG_BUS=1"
set "MGPU_FG_SUP_AUTOLAUNCH=1"
set "MGPU_FG_SUP_LAUNCHER=%TEST%\cons_fg_auto.bat"
start "prod" /min cmd /c "%TEST%\bench\perf\prod_fg_data.bat %FG_AUTO_FRAMES% > %P_LOG%\prod_console.log 2>&1"
ping -n %FG_AUTO_RUN_SECS% 127.0.0.1 >nul
echo [auto-test] killing harness (simulate game exit) ...
taskkill /F /IM fr_harness.exe >nul 2>&1
ping -n %FG_AUTO_EXIT_WAIT% 127.0.0.1 >nul
echo [auto-test] checking consumer supervisor exited ...
tasklist | findstr /I "mgpu_vrr_host.exe" >nul
if errorlevel 1 (echo [auto-test] consumer supervisor EXITED OK) else (echo [auto-test] FAIL: consumer supervisor still running & taskkill /F /IM mgpu_vrr_host.exe >nul 2>&1)
python "%TEST%\verify_fg_auto.py" --prod "%P_LOG%\prod_console.log" --cons "%C_LOG%\harness_consumer.log" --worker-dir "%C_LOG%" > "%TEST%\logs\fg_auto_verify.txt" 2>&1
type "%TEST%\logs\fg_auto_verify.txt"
exit /b %errorlevel%
