@echo off
chcp 65001 >nul
rem ============================================================================
rem  cons_wuchang_launch.bat <game_pid>
rem    ★ 2026-12-27 (producer autolaunch): fakerFG/FgGovernor launches this bat
rem      from inside the game (Job Object KILL_ON_JOB_CLOSE + game_pid binding).
rem      Sets the Wuchang live consumer env and runs mgpu_vrr_host.exe in bound
rem      mode: early spare prewarm; auto-exit when the game process exits.
rem    Do NOT taskkill other mgpu_vrr_host instances here.
rem ============================================================================
setlocal EnableExtensions
set "TEST=%~dp0"
if "%TEST:~-1%"=="\" set "TEST=%TEST:~0,-1%"
set "PIDARG=%~1"
if defined MGPU_SUP_LOG_DIR (set "MGPU_LOG_DIR=%MGPU_SUP_LOG_DIR%") else (set "MGPU_LOG_DIR=%TEST%\logs\instwuchang_live\cons")
if not exist "%MGPU_LOG_DIR%" mkdir "%MGPU_LOG_DIR%"
set "MGPU_FG_BUS=1"
set "MGPU_FG_SUP_BOUND=1"
set "MGPU_FG_SUP_EARLY=1"
set "MGPU_HOST_SECS=0"
if defined PIDARG set "MGPU_FG_GAME_PID=%PIDARG%"
set "MGPU_CONS_NO_KILL=1"
set "MGPU_CONS_APPEND=1"
if not defined MGPU_FG_SUP_WORKER_LOG set "MGPU_FG_SUP_WORKER_LOG=1"
set "MGPU_NO_FOCUS=1"
rem ---- Wuchang live consumer env (same as cons_wuchang_inst tag live) ----
call "%TEST%\wuchang_tag_env.bat" live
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
call "%TEST%\cons_wuchang.bat"
exit /b %errorlevel%
