@echo off
setlocal EnableExtensions
rem Auto test: FgGovernor/epoch/Supervisor handshake on the reproduction bench (fr_harness)
rem   logs: %TEST%\logs\fg_bsz_prod , %TEST%\logs\fg_bsz_cons , %TEST%\logs\fg_epoch_verify.txt
set "TEST=%~dp0"
if "%TEST:~-1%"=="\" set "TEST=%TEST:~0,-1%"
set "P_LOG=%TEST%\logs\fg_bsz_prod"
set "C_LOG=%TEST%\logs\fg_bsz_cons"
if exist "%P_LOG%" rmdir /s /q "%P_LOG%"
if exist "%C_LOG%" rmdir /s /q "%C_LOG%"
mkdir "%P_LOG%" >nul 2>&1
mkdir "%C_LOG%" >nul 2>&1
taskkill /F /IM mgpu_vrr_host.exe >nul 2>&1
taskkill /F /IM fr_harness.exe >nul 2>&1
timeout /t 1 /nobreak >nul

rem ---- prod: harness (fake fakerFG + FgGovernor) ----
set "MGPU_LOG_DIR=%P_LOG%"
set "MGPU_RECORD_COPY=1"
set "MGPU_COLOUR_POST_PRESENT=1"
set "MGPU_FR_CODEC=1"
set "HARNESS_FG_SCRIPT=on:6000,off:2500,on:6000,off:2500"
set "HARNESS_SIZE_SCRIPT=3840,2160,3840,2160,3840,2160:150;2560,1440,2560,1440,2560,1440:150;3840,2160,3840,2160,3840,2160:150"
set "MGPU_RESTART_ON_LAYOUT=1"
set "HARNESS_PRESENT_SYNC=0"
set "HARNESS_STAGE_TRACE=%P_LOG%\stages.log"
set "MGPU_PSTAGE=%P_LOG%\pstage.log"
if not defined FG_AUTO_FULL set "MGPU_HARNESS_NODATA=1"
rem NOTE: harness size must match consumer output (=monitor 3840x2160); 1080p harness + 4K XeFG canvas = black output
rem if not defined FG_AUTO_FULL set "HARNESS_W=3840"
rem if not defined FG_AUTO_FULL set "HARNESS_H=2160"
rem a visible moving pattern + ground-truth MV/depth (nodata without pattern = flat colour + unwritten MV/dp)
if not defined FG_AUTO_FULL set "MGPU_HARNESS_PATTERN=1"
set "MGPU_FG_BUS=1"
set "MGPU_FG_EVIDENCE_TIMEOUT_MS=0"
if not defined MGPU_COLOUR_PROTO set "MGPU_COLOUR_PROTO=stream"
start "prod" /min cmd /c "%TEST%\bench\perf\prod_base.bat 1200 > %P_LOG%\prod_console.log 2>&1"
timeout /t 3 /nobreak >nul

rem ---- consumer: real consumer (stream fr_direct) ----
set "MGPU_LOG_DIR=%C_LOG%"
if not defined MGPU_COLOUR_PROTO set "MGPU_COLOUR_PROTO=wgc"
set "MGPU_COLOUR_IMPL=fr_direct"
set "MGPU_MARKER_READ=1"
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
rem decode CSOs MUST match producer build (bin\shaders); stale bench\cso = black stream colour
set "MGPU_FR_CSO_DIR=%TEST%\bin\shaders"
set "MGPU_DUMP_1X_FRAMES=2"
set "MGPU_DUMP_1X_DIR=%C_LOG%"
set "MGPU_HOST_SECS=28"
call "%TEST%\bench\perf\cons_base.bat"
timeout /t 2 /nobreak >nul
taskkill /F /IM fr_harness.exe >nul 2>&1
taskkill /F /IM mgpu_vrr_host.exe >nul 2>&1

rem ---- verify ----
echo [bus] done; logs: %P_LOG% / %C_LOG%
exit /b 0
