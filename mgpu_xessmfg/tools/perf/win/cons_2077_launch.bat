@echo off
chcp 65001 >nul
rem ============================================================================
rem  cons_2077_launch.bat <game_pid>
rem    2026-12-27 (producer autolaunch, mirrors cons_wuchang_launch.bat):
rem      fakerFG/FgGovernor launches this bat from inside CP2077
rem      (Job Object KILL_ON_JOB_CLOSE + game_pid binding).
rem      Sets the CP2077 live consumer env (= run_2077_mvdppdma.bat auto +
rem      stream colour) and runs mgpu_vrr_host.exe in bound mode:
rem      early spare prewarm; auto-exit when the game process exits.
rem    Do NOT taskkill other mgpu_vrr_host instances here.
rem ============================================================================
setlocal EnableExtensions
set "TEST=%~dp0"
if "%TEST:~-1%"=="\" set "TEST=%TEST:~0,-1%"
set "PIDARG=%~1"
if defined MGPU_SUP_LOG_DIR (set "MGPU_LOG_DIR=%MGPU_SUP_LOG_DIR%") else (set "MGPU_LOG_DIR=%TEST%\logs\inst2077_live\cons")
if not exist "%MGPU_LOG_DIR%" mkdir "%MGPU_LOG_DIR%"
set "MGPU_FG_BUS=1"
set "MGPU_FG_SUP_BOUND=1"
set "MGPU_FG_SUP_EARLY=1"
if not defined MGPU_FG_WARM_STANDBY set "MGPU_FG_WARM_STANDBY=1"
if not defined MGPU_FG_HOT_STANDBY set "MGPU_FG_HOT_STANDBY=1"
if not defined MGPU_FG_HOT_STANDBY_DELAY_MS set "MGPU_FG_HOT_STANDBY_DELAY_MS=1500"
if not defined MGPU_BUS_INPROC_RESET set "MGPU_BUS_INPROC_RESET=1"
set "MGPU_HOST_SECS=0"
if defined PIDARG set "MGPU_FG_GAME_PID=%PIDARG%"
set "MGPU_CONS_NO_KILL=1"
if not defined MGPU_FG_SUP_WORKER_LOG set "MGPU_FG_SUP_WORKER_LOG=1"
set "MGPU_NO_FOCUS=1"
rem ---- CP2077 live consumer env (run_2077_mvdppdma.bat auto + stream colour) ----
if not defined MGPU_COLOUR_DMA set "MGPU_COLOUR_DMA=1"
if not defined MGPU_COLOUR_DIRECT set "MGPU_COLOUR_DIRECT=0"
if not defined MGPU_COLOUR_PACKED set "MGPU_COLOUR_PACKED=1"
if not defined MGPU_MVDP_DMA set "MGPU_MVDP_DMA=1"
if not defined MGPU_WGC_TRACE set "MGPU_WGC_TRACE=0"
if not defined MGPU_FLIP_TRACE set "MGPU_FLIP_TRACE=0"
if not defined MGPU_PACING_TRACE set "MGPU_PACING_TRACE=0"
if not defined MGPU_COLOUR_PROTO set "MGPU_COLOUR_PROTO=stream"
if not defined MGPU_COLOUR_IMPL set "MGPU_COLOUR_IMPL=fr_direct"
if not defined MGPU_COLOUR_POST_PRESENT set "MGPU_COLOUR_POST_PRESENT=1"
set "MGPU_HOST_FG_K=0"
set "MGPU_PRESENT_OWNER_K=4"
set "MGPU_K_CEILING=1"
set "MGPU_K_CEILING_START_K=2"
set "MGPU_K_CEIL_WARMUP_MS=2000"
set "MGPU_OWN_ASYNC=1"
set "MGPU_OWN_STREAM_EXEC=1"
set "MGPU_PF_DEPTH=2"
set "MGPU_PF_RATCHET=0"
set "MGPU_HOST_WAITABLE=1"
set "MGPU_OWN_WAITABLE=1"
if not defined MGPU_OWN_MAXLAT set "MGPU_OWN_MAXLAT=4"
if not defined MGPU_OWN_PRESENT_SYNC set "MGPU_OWN_PRESENT_SYNC=1"
set "MGPU_OWN_PACE=0"
set "MGPU_HAS_LIMITER=1"
call "%TEST%\cons_2077.bat"
exit /b %errorlevel%
