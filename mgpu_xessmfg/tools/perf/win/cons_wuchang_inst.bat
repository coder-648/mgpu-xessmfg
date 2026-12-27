@echo off
setlocal EnableExtensions
rem ============================================================
rem  cons_wuchang_inst.bat [tag] [seconds]
rem  Wuchang consumer env for an inst run (mirrors cons_2077_inst.bat):
rem    auto (default) = DMA full on (via pbz_tag_env) + V29 split fence
rem                     + auto k (CeilingSelector, START_K=2, warmup 2000)
rem    k2 / k3 / fr / m3 = fixed k / legacy fixed-4 tag
rem    auto_ll / auto_ll1 / auto_nd / auto_cd / auto_cdma / auto_notrim /
rem    auto_pll / auto_tear = A/B tags (same env as the 2077 launchers)
rem  usage: cons_wuchang_inst.bat [tag] [secs]
rem ============================================================
set "TAG=%~1"
if "%TAG%"=="" set "TAG=auto"
set "SECS=%~2"
if "%SECS%"=="" set "SECS=120"
if not defined MGPU_LOG_DIR set "MGPU_LOG_DIR=%~dp0logs\instwuchang_%TAG%\cons"
if not exist "%MGPU_LOG_DIR%" mkdir "%MGPU_LOG_DIR%"

rem tag -> producer/consumer DMA env (same values prod_pbz_inst wrote to ini)
call "%~dp0wuchang_tag_env.bat" %TAG%

rem traces default ON here; run_wuchang_mvdppdma.bat overrides to 0 (final baseline)
if not defined MGPU_WGC_TRACE set "MGPU_WGC_TRACE=1"
if not defined MGPU_FLIP_TRACE set "MGPU_FLIP_TRACE=1"
if not defined MGPU_PACING_TRACE set "MGPU_PACING_TRACE=1"
rem 2026-12-25: WGC colour (consumer captures the window) -- producer must NOT copy the game backbuffer
rem (stream colour copies from the swapchain backbuffer -> holds a bb ref -> Win+Tab ResizeBuffers INVALID_CALL).
rem colour MUST stay stream (WGC is being retired); the backbuffer reference issue is
rem handled in the producer (lists reset as soon as their GPU work completes).
if not defined MGPU_COLOUR_PROTO set "MGPU_COLOUR_PROTO=stream"
if not defined MGPU_COLOUR_IMPL set "MGPU_COLOUR_IMPL=fr_direct"
if not defined MGPU_COLOUR_POST_PRESENT set "MGPU_COLOUR_POST_PRESENT=1"

if /I "%TAG%"=="k2" (
  rem fixed k=2 -> producer cap 60Hz
  set "MGPU_HOST_FG_K=2"
  set "MGPU_PRESENT_OWNER_K=2"
  set "MGPU_K_CEILING=0"
) else if /I "%TAG%"=="bus" (
  rem 2026-12-27：事件总线真机回归（DMA/k 设置同 auto；MGPU_FG_BUS 等由 run_wuchang_bus_inst 环境传入）
  set "MGPU_HOST_FG_K=0"
  set "MGPU_PRESENT_OWNER_K=4"
  set "MGPU_K_CEILING=1"
  set "MGPU_K_CEILING_START_K=2"
  set "MGPU_K_CEIL_WARMUP_MS=2000"
) else if /I "%TAG%"=="live" (
  rem 2026-12-27：常驻/persistent supervisor 模式（early spare；MGPU_FG_SUP_PERSIST/EARLY 由 start_wuchang_live 传入）
  set "MGPU_HOST_FG_K=0"
  set "MGPU_PRESENT_OWNER_K=4"
  set "MGPU_K_CEILING=1"
  set "MGPU_K_CEILING_START_K=2"
  set "MGPU_K_CEIL_WARMUP_MS=2000"
) else if /I "%TAG%"=="auto" (
  rem auto k (CeilingSelector), start at k=2 (same as 2077 auto)
  set "MGPU_HOST_FG_K=0"
  set "MGPU_PRESENT_OWNER_K=4"
  set "MGPU_K_CEILING=1"
  set "MGPU_K_CEILING_START_K=2"
  set "MGPU_K_CEIL_WARMUP_MS=2000"
) else if /I "%TAG%"=="auto_ll" (
  rem V26 auto k + low-latency buffers
  set "MGPU_HOST_FG_K=0"
  set "MGPU_PRESENT_OWNER_K=4"
  set "MGPU_K_CEILING=1"
  set "MGPU_K_CEILING_START_K=2"
  set "MGPU_K_CEIL_WARMUP_MS=2000"
  set "MGPU_OWN_MAXLAT=2"
  set "MGPU_HOST_BUFFERS=4"
) else if /I "%TAG%"=="auto_ll1" (
  rem V26 most aggressive: MAXLAT=1 / BUFFERS=3
  set "MGPU_HOST_FG_K=0"
  set "MGPU_PRESENT_OWNER_K=4"
  set "MGPU_K_CEILING=1"
  set "MGPU_K_CEILING_START_K=2"
  set "MGPU_K_CEIL_WARMUP_MS=2000"
  set "MGPU_OWN_MAXLAT=1"
  set "MGPU_HOST_BUFFERS=3"
) else if /I "%TAG%"=="auto_nd" (
  rem V27 A/B: DMA off
  set "MGPU_HOST_FG_K=0"
  set "MGPU_PRESENT_OWNER_K=4"
  set "MGPU_K_CEILING=1"
  set "MGPU_K_CEILING_START_K=2"
  set "MGPU_K_CEIL_WARMUP_MS=2000"
) else if /I "%TAG%"=="auto_cd" (
  rem V28 A/B: DMA off + COLOUR_DIRECT=1
  set "MGPU_HOST_FG_K=0"
  set "MGPU_PRESENT_OWNER_K=4"
  set "MGPU_K_CEILING=1"
  set "MGPU_K_CEILING_START_K=2"
  set "MGPU_K_CEIL_WARMUP_MS=2000"
) else if /I "%TAG%"=="auto_cdma" (
  rem V29 A/B: colour DMA only
  set "MGPU_HOST_FG_K=0"
  set "MGPU_PRESENT_OWNER_K=4"
  set "MGPU_K_CEILING=1"
  set "MGPU_K_CEILING_START_K=2"
  set "MGPU_K_CEIL_WARMUP_MS=2000"
) else if /I "%TAG%"=="auto_pll" (
  rem V31 A/B: producer phase PLL on (known infeasible on 2077)
  set "MGPU_HOST_FG_K=0"
  set "MGPU_PRESENT_OWNER_K=4"
  set "MGPU_K_CEILING=1"
  set "MGPU_K_CEILING_START_K=2"
  set "MGPU_K_CEIL_WARMUP_MS=2000"
  set "MGPU_OWN_CHAIN_TRIM=0"
) else if /I "%TAG%"=="auto_notrim" (
  rem V30 A/B: chain trim disabled
  set "MGPU_HOST_FG_K=0"
  set "MGPU_PRESENT_OWNER_K=4"
  set "MGPU_K_CEILING=1"
  set "MGPU_K_CEILING_START_K=2"
  set "MGPU_K_CEIL_WARMUP_MS=2000"
  set "MGPU_OWN_CHAIN_TRIM=0"
) else if /I "%TAG%"=="auto_tear" (
  rem V30 A/B: ALLOW_TEARING + Present(0,0) + panel depth 1 (untested)
  set "MGPU_HOST_FG_K=0"
  set "MGPU_PRESENT_OWNER_K=4"
  set "MGPU_K_CEILING=1"
  set "MGPU_K_CEILING_START_K=2"
  set "MGPU_K_CEIL_WARMUP_MS=2000"
  set "MGPU_HOST_TEARING_FLAG=1"
  set "MGPU_OWN_PRESENT_SYNC=0"
  set "MGPU_OWN_MAXLAT=1"
  set "MGPU_HOST_BUFFERS=3"
) else if /I "%TAG%"=="k3" (
  rem fixed k=3 -> producer cap 40Hz
  set "MGPU_HOST_FG_K=3"
  set "MGPU_PRESENT_OWNER_K=3"
  set "MGPU_K_CEILING=0"
) else (
  rem fr / m3 / m3_long: fixed k=4
  set "MGPU_HOST_FG_K=4"
  set "MGPU_K_CEILING=0"
)
set "MGPU_OWN_ASYNC=1"
set "MGPU_OWN_STREAM_EXEC=1"
set "MGPU_PF_DEPTH=2"
set "MGPU_PF_RATCHET=0"
set "MGPU_HOST_WAITABLE=1"
set "MGPU_OWN_WAITABLE=1"
if not defined MGPU_OWN_MAXLAT (
  if /I "%TAG%"=="m3" (set "MGPU_OWN_MAXLAT=3") else if /I "%TAG%"=="m3_long" (set "MGPU_OWN_MAXLAT=3") else (set "MGPU_OWN_MAXLAT=4")
)
if not defined MGPU_OWN_PRESENT_SYNC set "MGPU_OWN_PRESENT_SYNC=1"
set "MGPU_OWN_PACE=0"
set "MGPU_HAS_LIMITER=1"
set "MGPU_HOST_SECS=%SECS%"
rem UE drops DLSS-G when the game is not foreground -> bring it back in front
set /a FOCUS_TOTAL=%SECS%+15
rem raise Wuchang first and let UE settle (focus loss -> eOff -> eOn -> 600ms quiet) before the
rem consumer supervisor starts, otherwise it may spawn a worker on the stale FG-on edge and
rem lose it 1s later (wasted worker init ~2-4s).
if not defined MGPU_NO_FOCUS if exist "%~dp0focus_wuchang.ps1" start "" /min powershell -NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File "%~dp0focus_wuchang.ps1" -Delay 0.2 -Total %FOCUS_TOTAL%
ping -n 3 127.0.0.1 >nul
call "%~dp0cons_wuchang.bat"
exit /b %errorlevel%
