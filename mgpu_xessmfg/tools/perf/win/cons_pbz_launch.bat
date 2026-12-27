@echo off
chcp 65001 >nul
rem ============================================================================
rem  cons_pbz_launch.bat <game_pid>
rem    2026-12-27 (producer autolaunch, mirrors cons_2077_launch.bat /
rem    cons_wuchang_launch.bat): fakerFG/FgGovernor launches this bat from
rem    inside PBZ (Job Object KILL_ON_JOB_CLOSE + game_pid binding).
rem    Sets the PBZ live consumer env (= cons_pbz_inst.bat auto + stream colour
rem    + PBZ/UE5 compat defaults from cons_pbz.bat) and runs mgpu_vrr_host.exe
rem    in bound mode: early spare prewarm; auto-exit when PBZ exits.
rem    Do NOT taskkill other mgpu_vrr_host instances here.
rem ============================================================================
setlocal EnableExtensions
set "TEST=%~dp0"
if "%TEST:~-1%"=="\" set "TEST=%TEST:~0,-1%"
set "PIDARG=%~1"
if defined MGPU_SUP_LOG_DIR (set "MGPU_LOG_DIR=%MGPU_SUP_LOG_DIR%") else (set "MGPU_LOG_DIR=%TEST%\logs\instpbz_live\cons")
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
rem ---- PBZ live consumer env (cons_pbz_inst.bat auto + stream colour) ----
call "%TEST%\pbz_tag_env.bat" auto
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
call "%TEST%\cons_pbz.bat"
exit /b %errorlevel%
