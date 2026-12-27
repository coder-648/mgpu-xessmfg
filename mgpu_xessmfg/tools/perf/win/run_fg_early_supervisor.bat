@echo off
setlocal EnableExtensions
rem ============================================================================
rem  run_fg_early_supervisor.bat  -- reproduction bench: EARLY/PERSISTENT supervisor
rem    2026-12-27 (early supervisor design)
rem    * start consumer supervisor FIRST (before producer/FG on)
rem    * harness starts later with HARNESS_FG_SCRIPT=off:8000,on:30000 (game FG stays OFF
rem      for 8s after startup; window exists; producer FgGovernor/event link appears at start)
rem    * expect: S waits for producer link -> joins -> early spare prewarm (parked, no DfSync/
rem      ring/capture, no exit 43 loop) -> FG ON -> SessionRequest -> spare promoted/reused ->
rem      attach producer -> ACTIVE -> present ready; single sid, no worker exit.
rem  env overrides: FG_EARLY_SCRIPT (HARNESS_FG_SCRIPT), FG_EARLY_RUN_SECS, FG_EARLY_FRAMES
rem ============================================================================
set "TEST=%~dp0"
if "%TEST:~-1%"=="\" set "TEST=%TEST:~0,-1%"
set "P_LOG=%TEST%\logs\fg_early_prod"
set "C_LOG=%TEST%\logs\fg_early_cons"
if exist "%P_LOG%" rmdir /s /q "%P_LOG%"
if exist "%C_LOG%" rmdir /s /q "%C_LOG%"
mkdir "%P_LOG%" >nul 2>&1
mkdir "%C_LOG%" >nul 2>&1
if not defined FG_EARLY_SCRIPT set "FG_EARLY_SCRIPT=off:8000,on:30000"
if not defined FG_EARLY_RUN_SECS set "FG_EARLY_RUN_SECS=26"
if not defined FG_EARLY_FRAMES set "FG_EARLY_FRAMES=1500"
if not defined FG_EARLY_CYCLES set "FG_EARLY_CYCLES=1"
if not defined FG_EARLY_SCRIPT2 set "FG_EARLY_SCRIPT2=on:20000"
if not defined FG_EARLY_RUN_SECS2 set "FG_EARLY_RUN_SECS2=10"
taskkill /F /IM mgpu_vrr_host.exe >nul 2>&1
taskkill /F /IM fr_harness.exe >nul 2>&1
ping -n 2 127.0.0.1 >nul

rem ---- 1) consumer supervisor FIRST (early/persistent; deadline unlimited) ----
set "MGPU_LOG_DIR=%C_LOG%"
set "MGPU_FG_BUS=1"
set "MGPU_FG_SUP_PERSIST=1"
set "MGPU_FG_SUP_EARLY=1"
set "MGPU_FG_SUP_TRACE=1"
set "MGPU_HOST_SECS=0"
set "MGPU_FG_WARM_STANDBY=1"
set "MGPU_FG_HOT_STANDBY=1"
set "MGPU_FG_HOT_STANDBY_DELAY_MS=1500"
set "MGPU_FG_EVIDENCE_TIMEOUT_MS=1500"
set "MGPU_FG_STANDBY_TEARDOWN_MS=20000"
set "MGPU_COLOUR_PROTO=stream"
set "MGPU_COLOUR_IMPL=fr_direct"
set "MGPU_MARKER_READ=0"
set "MGPU_WGC_LAGMARK=0"
set "MGPU_HOST_FG_K=4"
set "MGPU_HARNESS_HUDLESS=1"
set "MGPU_FR_CODEC=1"
set "MGPU_MV_IMPL=fr_direct"
set "MGPU_DP_IMPL=fr_direct"
set "MGPU_UI_PROTO=codec"
set "MGPU_UI_IMPL=fr_direct"
set "MGPU_MV_SCALE_PCT=100"
set "MGPU_DEPTH_FP16=1"
set "MGPU_FSR_REGULATE=1"
set "MGPU_HAS_LIMITER=0"
set "MGPU_CREDIT=1"
set "MGPU_OWN_ASYNC=1"
set "MGPU_OWN_STREAM_EXEC=1"
set "MGPU_PF_DEPTH=2"
set "MGPU_PF_RATCHET=0"
set "MGPU_PF_THREAD=1"
set "MGPU_RESTART_ON_LAYOUT=0"
set "MGPU_PACING_TRACE=1"
set "MGPU_FLIP_TRACE=1"
set "MGPU_HOST_WAITABLE=1"
set "MGPU_OWN_WAITABLE=1"
set "MGPU_OWN_MAXLAT=4"
set "MGPU_OWN_PRESENT_SYNC=1"
set "MGPU_OWN_PACE=0"
set "MGPU_OWN_DIAG=1"
set "MGPU_FR_CSO_DIR=%TEST%\bin\shaders"
start "cons" /min cmd /c "%TEST%\bench\perf\cons_base.bat"
ping -n 4 127.0.0.1 >nul

rem ---- 2) producer harness later: FG stays OFF for 8s after harness start ----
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
set "HARNESS_FG_SCRIPT=%FG_EARLY_SCRIPT%"
set "HARNESS_HZ=30"
set "HARNESS_PRESENT_SYNC=0"
set "HARNESS_STAGE_TRACE=%P_LOG%\stages.log"
set "MGPU_PSTAGE=%P_LOG%\pstage.log"
set "MGPU_FG_BUS=1"
rem ---- cycle 1: FG off:8000 then on; supervisor started first ----
start "prod" /min cmd /c "%TEST%\bench\perf\prod_fg_data.bat %FG_EARLY_FRAMES% > %P_LOG%\prod_console.log 2>&1"
ping -n %FG_EARLY_RUN_SECS% 127.0.0.1 >nul
taskkill /F /IM fr_harness.exe >nul 2>&1
ping -n 3 127.0.0.1 >nul
rem ---- optional cycle 2: persistent supervisor waits for producer gone then serves a new game ----
if %FG_EARLY_CYCLES% GEQ 2 (
  set "HARNESS_FG_SCRIPT=%FG_EARLY_SCRIPT2%"
  start "prod2" /min cmd /c "%TEST%\bench\perf\prod_fg_data.bat %FG_EARLY_FRAMES% >> %P_LOG%\prod_console.log 2>&1"
  ping -n %FG_EARLY_RUN_SECS2% 127.0.0.1 >nul
  taskkill /F /IM fr_harness.exe >nul 2>&1
  ping -n 3 127.0.0.1 >nul
)
taskkill /F /IM mgpu_vrr_host.exe >nul 2>&1
ping -n 2 127.0.0.1 >nul

python "%TEST%\verify_fg_early.py" --prod "%P_LOG%\prod_console.log" --prod-fg "%P_LOG%\fakerFG.log" --cons "%C_LOG%\harness_consumer.log" --cycles %FG_EARLY_CYCLES% > "%TEST%\logs\fg_early_verify.txt" 2>&1
type "%TEST%\logs\fg_early_verify.txt"
exit /b %errorlevel%
