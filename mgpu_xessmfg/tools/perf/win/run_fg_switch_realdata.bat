@echo off
setlocal EnableExtensions
rem ============================================================================
rem  run_fg_switch_realdata.bat - reproduction bench: continuous FG<->1X switching
rem    on a REAL dataset replay (fr_harness --data is also the FgGovernor)
rem    - harness: HARNESS_FG_SCRIPT=on:10000,off:3000,... (repeats)
rem    - consumer: formal env (stream fr_direct + OWN_ASYNC + OWN_STREAM_EXEC + waitable ...)
rem    - screenshot every 750ms -> logs\fg_switch_shots\ (shot_loop.ps1)
rem    - verify_fg_epoch_harness.py checks epoch/worker restart/producer_ready
rem  env overrides: FG_SWITCH_DATA / FG_SWITCH_SCRIPT / FG_SWITCH_FRAMES /
rem                 FG_SWITCH_HOST_SECS / FG_SWITCH_SHOTS(=0 disable screenshots)
rem                 FG_SWITCH_PATTERN=1 -> use synthetic black/white stripe pattern
rem                 (MGPU_HARNESS_NODATA=1 + MGPU_HARNESS_PATTERN=1) instead of dataset
rem ============================================================================
set "TEST=%~dp0"
if "%TEST:~-1%"=="\" set "TEST=%TEST:~0,-1%"
set "P_LOG=%TEST%\logs\fg_switch_prod"
set "C_LOG=%TEST%\logs\fg_switch_cons"
set "SHOT=%TEST%\logs\fg_switch_shots"
if exist "%P_LOG%" rmdir /s /q "%P_LOG%"
if exist "%C_LOG%" rmdir /s /q "%C_LOG%"
if exist "%SHOT%" rmdir /s /q "%SHOT%"
mkdir "%P_LOG%" >nul 2>&1
mkdir "%C_LOG%" >nul 2>&1
mkdir "%SHOT%" >nul 2>&1
if not defined FG_SWITCH_DATA set "FG_SWITCH_DATA=D:\mgpu_dataset\20261219_r10_v18_raw"
if not defined FG_SWITCH_SCRIPT set "FG_SWITCH_SCRIPT=on:10000,off:3000,on:10000,off:3000"
if not defined FG_SWITCH_FRAMES set "FG_SWITCH_FRAMES=1600"
if not defined FG_SWITCH_HOST_SECS set "FG_SWITCH_HOST_SECS=56"
if not defined FG_SWITCH_SHOTS set "FG_SWITCH_SHOTS=1"
taskkill /F /IM mgpu_vrr_host.exe >nul 2>&1
taskkill /F /IM fr_harness.exe >nul 2>&1
ping -n 2 127.0.0.1 >nul

rem ---- prod: harness (real dataset replay + FgGovernor script; no NODATA/PATTERN) ----
set "MGPU_LOG_DIR=%P_LOG%"
set "MGPU_RECORD_COPY=1"
set "MGPU_COLOUR_POST_PRESENT=1"
set "MGPU_FR_CODEC=1"
set "MGPU_TRANSPORT=codec"
set "MGPU_CODEC=1"
set "MGPU_PACE=1"
set "MGPU_CREDIT=0"
set "MGPU_XM_SLOTS=16"
set "MGPU_PF_THREAD=1"
set "HARNESS_FG_SCRIPT=%FG_SWITCH_SCRIPT%"
set "HARNESS_HZ=30"
set "HARNESS_PRESENT_SYNC=0"
if "%FG_SWITCH_PATTERN%"=="1" (
  rem synthetic black/white stripe pattern + frame-id tiles + GT MV/depth, no dataset
  set "MGPU_HARNESS_DATA="
  set "MGPU_HARNESS_RAW_SL=0"
  set "MGPU_HARNESS_DATASET_COLOUR="
  set "MGPU_HARNESS_NODATA=1"
  set "MGPU_HARNESS_PATTERN=1"
) else (
  set "MGPU_HARNESS_DATA=%FG_SWITCH_DATA%"
  set "MGPU_HARNESS_RAW_SL=0"
  set "MGPU_HARNESS_DATASET_COLOUR=1"
  set "MGPU_HARNESS_NODATA="
  set "MGPU_HARNESS_PATTERN="
)
set "HARNESS_STAGE_TRACE=%P_LOG%\stages.log"
set "MGPU_PSTAGE=%P_LOG%\pstage.log"
echo [fg_switch] data=%FG_SWITCH_DATA% pattern=%FG_SWITCH_PATTERN% script=%FG_SWITCH_SCRIPT% frames=%FG_SWITCH_FRAMES% host_secs=%FG_SWITCH_HOST_SECS%
start "prod" /min cmd /c "%TEST%\bench\perf\prod_base.bat %FG_SWITCH_FRAMES% > %P_LOG%\prod_console.log 2>&1"

rem ---- wait for producer ready (14GB real dataset load; wait for FgGovernor on line) ----
powershell -NoProfile -Command "$d=(Get-Date).AddSeconds(150); while((Get-Date) -lt $d){ if(Test-Path '%P_LOG%\prod_console.log'){ if(Select-String -Path '%P_LOG%\prod_console.log' -Pattern 'FgGovernor on' -SimpleMatch -Quiet){ exit 0 } } Start-Sleep -Milliseconds 300 }; exit 1"
if errorlevel 1 (
  echo [fg_switch][FAIL] producer FgGovernor not ready - see %P_LOG%\prod_console.log
  type "%P_LOG%\prod_console.log"
  exit /b 1
)
rem record governor wallclock (harness gov: t= is relative to it; used to align screenshots)
powershell -NoProfile -Command "$t=[DateTime]::UtcNow; $t.ToString('o') | Set-Content -Encoding ASCII '%P_LOG%\gov_t0.txt'; ('{0}' -f $t.Ticks) | Set-Content -Encoding ASCII '%P_LOG%\gov_t0_ticks.txt'"
ping -n 2 127.0.0.1 >nul

rem ---- consumer: formal env (stream fr_direct + async + streamExec + waitable ...) ----
set "MGPU_LOG_DIR=%C_LOG%"
set "MGPU_COLOUR_PROTO=stream"
set "MGPU_COLOUR_IMPL=fr_direct"
set "MGPU_COLOUR_POST_PRESENT=1"
set "MGPU_FR_CODEC=1"
set "MGPU_MV_IMPL=fr_direct"
set "MGPU_DP_IMPL=fr_direct"
set "MGPU_UI_PROTO=codec"
set "MGPU_UI_IMPL=fr_direct"
set "MGPU_MV_SCALE_PCT=100"
set "MGPU_DEPTH_FP16=1"
set "MGPU_HARNESS_HUDLESS=1"
set "MGPU_RESTART_ON_LAYOUT=0"
set "MGPU_MARKER=0"
set "MGPU_MARKER_READ=0"
set "MGPU_WGC_LAGMARK=0"
set "MGPU_PF_THREAD=1"
set "MGPU_PF_DEPTH=2"
set "MGPU_PF_RATCHET=0"
set "MGPU_COLOUR_DIRECT_SRV=1"
set "MGPU_COLOUR_D11=0"
set "MGPU_HUDLESS_LUT=1"
set "MGPU_LUT_EVERY=4"
set "MGPU_FSR_REGULATE=1"
set "MGPU_HAS_LIMITER=1"
set "MGPU_CREDIT=1"
set "MGPU_OWN_ASYNC=1"
set "MGPU_OWN_STREAM_EXEC=1"
set "MGPU_HOST_WAITABLE=1"
set "MGPU_OWN_WAITABLE=1"
set "MGPU_OWN_MAXLAT=4"
set "MGPU_OWN_PRESENT_SYNC=1"
set "MGPU_OWN_PACE=0"
set "MGPU_HOST_BUFFERS=6"
set "MGPU_OWN_DEPTH_INV=1"
set "MGPU_OWN_UI_MODE=1"
set "MGPU_OWN_COPY_Q=1"
set "MGPU_OWN_DIAG=1"
set "MGPU_HOST_FG_K=4"
set "MGPU_K_CEILING=0"
set "MGPU_FR_CSO_DIR=%TEST%\bin\shaders"
set "MGPU_FLIP_TRACE=1"
set "MGPU_PACING_TRACE=1"
set "MGPU_HOST_SECS=%FG_SWITCH_HOST_SECS%"
set "MGPU_DUMP_1X_FRAMES=2"
set "MGPU_DUMP_1X_DIR=%C_LOG%"

if "%FG_SWITCH_SHOTS%"=="1" (
  start "" /min powershell -NoProfile -ExecutionPolicy Bypass -File "%TEST%\shot_loop.ps1" -OutDir "%SHOT%" -IntervalMs 750 -DurationSec %FG_SWITCH_HOST_SECS%
)
call "%TEST%\bench\perf\cons_base.bat"
ping -n 3 127.0.0.1 >nul
taskkill /F /IM fr_harness.exe >nul 2>&1
taskkill /F /IM mgpu_vrr_host.exe >nul 2>&1
ping -n 2 127.0.0.1 >nul

rem ---- verify (epoch/worker/producer reconnect sequence; expect >=4 FG-on edges) ----
python "%TEST%\verify_fg_epoch_harness.py" --prod "%P_LOG%\prod_console.log" --cons "%C_LOG%\harness_consumer.log" --producer "%P_LOG%\xess_mfg_producer.log" --expect-on 4 > "%TEST%\logs\fg_switch_verify.txt" 2>&1
type "%TEST%\logs\fg_switch_verify.txt"
exit /b %errorlevel%
