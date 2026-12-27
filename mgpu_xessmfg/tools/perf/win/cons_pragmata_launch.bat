@echo off
chcp 65001 >nul
rem ============================================================================
rem  cons_pragmata_launch.bat <game_pid>
rem    2026-12-27 (producer autolaunch, mirrors cons_khazan_launch.bat): fakerFG/
rem    FgGovernor launches this bat from inside PRAGMATA (RE Engine; Job Object
rem    KILL_ON_JOB_CLOSE + game_pid binding).
rem    Sets the PRAGMATA live consumer env (= cons_pragmata auto + stream colour)
rem    and runs mgpu_vrr_host.exe in bound mode: early spare prewarm; auto-exit
rem    when PRAGMATA exits.  Do NOT taskkill other mgpu_vrr_host instances.
rem ============================================================================
setlocal EnableExtensions
set "TEST=%~dp0"
if "%TEST:~-1%"=="\" set "TEST=%TEST:~0,-1%"
set "PIDARG=%~1"
if defined MGPU_SUP_LOG_DIR (set "MGPU_LOG_DIR=%MGPU_SUP_LOG_DIR%") else (set "MGPU_LOG_DIR=%TEST%\logs\instpragmata_live\cons")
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
rem ---- PRAGMATA live consumer env (pragmata_tag_env auto + stream colour) ----
call "%TEST%\pragmata_tag_env.bat" auto
if not defined MGPU_WGC_TRACE set "MGPU_WGC_TRACE=0"
if not defined MGPU_PACING_TRACE set "MGPU_PACING_TRACE=0"
rem ★ 2026-12-28: 仅诊断（逐 present 一行 CSV，不改任何呈现行为）—— 用来量真实 flip/s
if not defined MGPU_FLIP_TRACE set "MGPU_FLIP_TRACE=1"
if not defined MGPU_COLOUR_PROTO set "MGPU_COLOUR_PROTO=stream"
if not defined MGPU_COLOUR_IMPL set "MGPU_COLOUR_IMPL=fr_direct"
if not defined MGPU_COLOUR_POST_PRESENT set "MGPU_COLOUR_POST_PRESENT=1"
set "MGPU_HOST_FG_K=0"
set "MGPU_PRESENT_OWNER_K=4"
rem ★ 2026-12-28 定论：双卡链路放弃 UI 合成（UI 原图 RGBA8 成本>收益）→ UI 流关闭、uiMode=NONE
rem ★ 2026-12-28 实验（双卡 + UI 并行）：引擎在 3080 Ti（high-performance），消费端固定在显示卡 AMD
if not defined MGPU_ADAPTER set "MGPU_ADAPTER=0"
if not defined MGPU_UI_OFF set "MGPU_UI_OFF=1"
if not defined MGPU_OWN_UI_MODE set "MGPU_OWN_UI_MODE=1"
set "MGPU_K_CEILING=1"
set "MGPU_K_CEILING_START_K=2"
set "MGPU_K_CEIL_WARMUP_MS=2000"
rem ★ 2026-12-28: verify 环节取消（off）+ 名义输出（不吃 flip 计数）：升降 k 由 gpu_busy 供给 / under 欠供驱动
set "MGPU_K_CEIL_VERIFY=off"
rem ★ 2026-12-28: 名义输出连续出带 ≥1.5s 才算欠供（躲开降 k 后游戏爬升瞬态）
set "MGPU_K_CEIL_UNDER_SLOW_MS=1500"
rem ★ 2026-12-28: k 只由 gpu_busy 决定（want k = ceil(target / F_tail)）
set "MGPU_K_CEIL_GPU_ONLY=1"
rem ★ 2026-12-28: gpu_busy 改用 **旧探针**（2077 同一条路径）；RE 每帧只有 5~7 次
rem   ExecuteCommandLists（probe CSV 实测 intercepts p50=5, busy p50=18.0ms/p90=21.0ms）→
rem   intercepts 门槛 8 → 4；busy/wall 门 0.50 → 0.35（限帧 wall=tick 时 18/40=0.45）
set "MGPU_K_CEIL_GPU_SRC=probe"
if not defined MGPU_K_CEIL_GPU_IP_MIN set "MGPU_K_CEIL_GPU_IP_MIN=4"
if not defined MGPU_K_CEIL_GPU_BOUND set "MGPU_K_CEIL_GPU_BOUND=0.35"
set "MGPU_OWN_ASYNC=1"
set "MGPU_OWN_STREAM_EXEC=1"
rem ★ 2026-12-28: 批到达前移 —— 预取深度 2→3（worker 提前一批备好，presenter take 不再等）
set "MGPU_PF_DEPTH=3"
if not defined MGPU_PF_DEPTH_MAX set "MGPU_PF_DEPTH_MAX=3"
set "MGPU_PF_RATCHET=0"
set "MGPU_HOST_WAITABLE=1"
set "MGPU_OWN_WAITABLE=1"
if not defined MGPU_OWN_MAXLAT set "MGPU_OWN_MAXLAT=4"
if not defined MGPU_OWN_PRESENT_SYNC set "MGPU_OWN_PRESENT_SYNC=1"
set "MGPU_OWN_PACE=0"
set "MGPU_HAS_LIMITER=1"
call "%TEST%\cons_pragmata.bat"
exit /b %errorlevel%
