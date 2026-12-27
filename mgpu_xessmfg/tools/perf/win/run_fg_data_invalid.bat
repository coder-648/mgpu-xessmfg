@echo off
setlocal EnableExtensions
rem ============================================================================
rem  run_fg_data_invalid.bat  -- reproduction bench: FG data validity / DataHold1X
rem    2026-12-27 (docs/rewrite/89 §2 / 90)
rem    * producer injects single-frame data faults while game FG stays ON:
rem      valid / no_mv / no_dp / stale_tag / mv_suspect / dim_bad / colour
rem    * expect: producer emits colour-only | kFrameDataInvalid + reason;
rem      consumer [fg-data] hold reason=... -> recovered (prev invalid + cut(2));
rem      session/worker/k unchanged, no worker restart, writer output 1X real-only.
rem  env: FG_DATA_SCRIPT (HARNESS_DATA_SCRIPT), FG_DATA_RUN_SECS, FG_DATA_FRAMES,
rem       MGPU_FG_DATA_HOLD=0 / MGPU_FG_DATA_RECOVER_VALID=N for A/B.
rem ============================================================================
set "TEST=%~dp0"
if "%TEST:~-1%"=="\" set "TEST=%TEST:~0,-1%"
set "P_LOG=%TEST%\logs\fg_data_prod"
set "C_LOG=%TEST%\logs\fg_data_cons"
if exist "%P_LOG%" rmdir /s /q "%P_LOG%"
if exist "%C_LOG%" rmdir /s /q "%C_LOG%"
mkdir "%P_LOG%" >nul 2>&1
mkdir "%C_LOG%" >nul 2>&1
if not defined FG_DATA_SCRIPT set "FG_DATA_SCRIPT=valid:3000,no_mv:1200,valid:2500,stale_tag:1200,valid:2500,mv_suspect:1200,valid:2500,dim_bad:1200,valid:2500,colour:1200,valid:4000"
if not defined FG_DATA_RUN_SECS set "FG_DATA_RUN_SECS=30"
if not defined FG_DATA_FRAMES set "FG_DATA_FRAMES=1800"
taskkill /F /IM mgpu_vrr_host.exe >nul 2>&1
taskkill /F /IM fr_harness.exe >nul 2>&1
ping -n 2 127.0.0.1 >nul

rem ---- producer: harness (synthetic moving pattern + GT MV/depth; FG stays ON) ----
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
set "HARNESS_DATA_SCRIPT=%FG_DATA_SCRIPT%"
set "HARNESS_HZ=30"
set "HARNESS_PRESENT_SYNC=0"
set "HARNESS_STAGE_TRACE=%P_LOG%\stages.log"
set "MGPU_PSTAGE=%P_LOG%\pstage.log"
set "MGPU_FG_BUS=1"
set "MGPU_FG_EVIDENCE_TIMEOUT_MS=0"
if not defined MGPU_COLOUR_PROTO set "MGPU_COLOUR_PROTO=stream"
start "prod" /min cmd /c "%TEST%\bench\perf\prod_fg_data.bat %FG_DATA_FRAMES% > %P_LOG%\prod_console.log 2>&1"
ping -n 4 127.0.0.1 >nul

rem ---- consumer: stream packet path (colour=MV=DP same slot/fence) ----
set "MGPU_LOG_DIR=%C_LOG%"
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
set "MGPU_HOST_SECS=%FG_DATA_RUN_SECS%"
call "%TEST%\bench\perf\cons_base.bat"
ping -n 3 127.0.0.1 >nul
taskkill /F /IM fr_harness.exe >nul 2>&1
taskkill /F /IM mgpu_vrr_host.exe >nul 2>&1
ping -n 2 127.0.0.1 >nul

rem ---- verify ----
python "%TEST%\verify_fg_data_invalid.py" --prod "%P_LOG%\fakerFG.log" --prod-console "%P_LOG%\prod_console.log" --cons "%C_LOG%\harness_consumer.log" > "%TEST%\logs\fg_data_verify.txt" 2>&1
type "%TEST%\logs\fg_data_verify.txt"
exit /b %errorlevel%
