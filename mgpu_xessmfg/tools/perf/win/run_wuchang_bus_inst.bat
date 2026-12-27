@echo off
chcp 65001 >nul
setlocal EnableExtensions
cd /d "%~dp0"
rem ============================================================
rem  run_wuchang_bus_inst.bat [seconds]  -- Wuchang REAL-MACHINE regression:
rem    EVENT BUS path (MGPU_FG_BUS=1, P/S/W 长连接 + 状态机) + P3 warm/hot standby
rem    + in-proc canvas rebuild (MGPU_BUS_INPROC_RESET=1) + adopt/fence 修复
rem  Mirrors run_wuchang_inst.bat flow (preflight -> prod ini/Steam -> gameplay
rem    -> consumer N sec -> summary), tag = bus (run dir logs\instwuchang_bus).
rem  Overridable env: MGPU_FG_BUS, MGPU_BUS_INPROC_RESET, MGPU_FG_WARM_STANDBY,
rem    MGPU_FG_HOT_STANDBY, MGPU_FG_HOT_STANDBY_DELAY_MS, MGPU_WGC_TRACE...
rem  Wuchang rules: HDR OFF, DLSS SR ON, DLSS Frame Generation ON.
rem ============================================================
set "SECS=%~1"
if "%SECS%"=="" set "SECS=120"
if not defined MGPU_FG_BUS set "MGPU_FG_BUS=1"
if not defined MGPU_BUS_INPROC_RESET set "MGPU_BUS_INPROC_RESET=1"
if not defined MGPU_FG_WARM_STANDBY set "MGPU_FG_WARM_STANDBY=1"
if not defined MGPU_FG_HOT_STANDBY set "MGPU_FG_HOT_STANDBY=1"
if not defined MGPU_FG_HOT_STANDBY_DELAY_MS set "MGPU_FG_HOT_STANDBY_DELAY_MS=1500"
rem ★ 2026-12-27：Wuchang 地图传送/载入常 >450ms 无 FG 证据 → 证据超时放宽到 1500ms；
rem   Suspended 1X 保活窗口 20s（载入结束会由 P 的 evidence auto-resume 直接回 Active，不重建 worker）。
if not defined MGPU_FG_EVIDENCE_TIMEOUT_MS set "MGPU_FG_EVIDENCE_TIMEOUT_MS=1500"
if not defined MGPU_FG_STANDBY_TEARDOWN_MS set "MGPU_FG_STANDBY_TEARDOWN_MS=20000"
if not defined MGPU_WGC_TRACE set "MGPU_WGC_TRACE=0"
if not defined MGPU_FLIP_TRACE set "MGPU_FLIP_TRACE=0"
if not defined MGPU_PACING_TRACE set "MGPU_PACING_TRACE=0"
echo ============================================================
echo  Wuchang BUS regression  secs=%SECS%
echo    MGPU_FG_BUS=%MGPU_FG_BUS%  MGPU_BUS_INPROC_RESET=%MGPU_BUS_INPROC_RESET%
echo    warm_standby=%MGPU_FG_WARM_STANDBY%  hot_standby=%MGPU_FG_HOT_STANDBY%  hot_delay_ms=%MGPU_FG_HOT_STANDBY_DELAY_MS%
echo    evidence_timeout_ms=%MGPU_FG_EVIDENCE_TIMEOUT_MS%  standby_teardown_ms=%MGPU_FG_STANDBY_TEARDOWN_MS%
echo  logs: %~dp0logs\instwuchang_bus   (prod: prod\  cons: cons\)
echo ============================================================
call "%~dp0run_wuchang_inst.bat" bus %SECS%
exit /b %errorlevel%
