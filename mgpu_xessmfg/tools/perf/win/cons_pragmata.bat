@echo off
chcp 65001 >nul
setlocal EnableExtensions
rem ============================================================
rem  cons_pragmata.bat -- mgpu_vrr_host consumer for PRAGMATA (RE Engine)
rem  Mirrors cons_khazan.bat / cons_pbz.bat (4K, 100% MV/DP, UI off, auto k,
rem  restart-on-layout) plus RE Engine compat defaults (SL tag lane, reversed-Z
rem  depth, no jittered-MV flag: libxess_fg Execute returns -3 on UE/RE with it).
rem  usage: PRAGMATA running in gameplay with DLSS Super Resolution + DLSS FG ON
rem ============================================================
set "TEST=%~dp0"
set "BIN=%TEST%bin"
if not defined MGPU_LOG_DIR set "MGPU_LOG_DIR=%TEST%logs\gamepragmata"
if not exist "%MGPU_LOG_DIR%" mkdir "%MGPU_LOG_DIR%"
set "LOG=%MGPU_LOG_DIR%\gamepragmata_consumer.log"
set "MGPU_RUN_TAG=gamepragmata"
if not defined MGPU_CONS_NO_KILL (
  taskkill /F /IM mgpu_vrr_host.exe >nul 2>&1
)
timeout /t 1 /nobreak >nul
if not exist "%BIN%\mgpu_vrr_host.exe" (echo [FAIL] %BIN%\mgpu_vrr_host.exe missing & pause & exit /b 1)

set "MGPU_HOST_SOURCE=game"
set "MGPU_GAME_EXE=PRAGMATA.exe"
set "MGPU_HOST_FG=1"
set "MGPU_HOST_FG_MV=1"
set "MGPU_HOST_FAKE_MV=0"
set "MGPU_HOST_FG_LOG=1"
set "MGPU_HOST_CHAIN=desc"
if not defined MGPU_HOST_FG_K set "MGPU_HOST_FG_K=0"
if not defined MGPU_HOST_BUFFERS set "MGPU_HOST_BUFFERS=6"
set "MGPU_FG_MAXLAT=11"
if not defined MGPU_HOST_WAITABLE set "MGPU_HOST_WAITABLE=1"
if not defined MGPU_HOST_TEARING_FLAG set "MGPU_HOST_TEARING_FLAG=0"
rem ★ 2026-12-28 消费卡开销实验：2=httransparent（不用 WS_EX_LAYERED，避免 DWM 重定向合成 4K@120 覆盖窗）
if not defined MGPU_HOST_CLICK_THROUGH set "MGPU_HOST_CLICK_THROUGH=2"
set "MGPU_HOST_INPUT_FORWARD=0"
set "MGPU_VRR_PRESENT=1"
if not defined MGPU_V4_H_EQ_C set "MGPU_V4_H_EQ_C=1"
set "MGPU_FLIP_ANCHOR=0"
set "MGPU_VRR_POLICY_DRIVE=0"
set "MGPU_K_BAND_VSYNC=1"
if not defined MGPU_PF_THREAD set "MGPU_PF_THREAD=1"
set "MGPU_PACER=0"
set "MGPU_FRAME_METER=0"
set "MGPU_SW_CPU_PACE=0"
set "MGPU_FLIP_QUEUE=0"
set "MGPU_XEFG_PACING=self"
set "MGPU_FLIP_METER=sw"
set "MGPU_SW_VARIANCE=0"
if not defined MGPU_MARKER_READ set "MGPU_MARKER_READ=1"
if not defined MGPU_COLOUR_PROTO set "MGPU_COLOUR_PROTO=wgc"
if not defined MGPU_WGC_LAGMARK set "MGPU_WGC_LAGMARK=0"
if not defined MGPU_WGC_PROFILE set "MGPU_WGC_PROFILE=lowlat"
if not defined MGPU_WGC_LANE set "MGPU_WGC_LANE=1"
if not defined MGPU_COLOUR_DIRECT_SRV set "MGPU_COLOUR_DIRECT_SRV=1"
if not defined MGPU_COLOUR_D11 set "MGPU_COLOUR_D11=0"
if not defined MGPU_LUT_EVERY set "MGPU_LUT_EVERY=4"
rem UI patch / UI stream / hudless default OFF (same as cons_khazan.bat)
rem ★ 2026-12-28 定论：双卡链路放弃 UI 合成（成本>收益）→ UI 流关闭 / uiMode=NONE
rem   （想再实验：MGPU_UI_OFF=0 + MGPU_OWN_UI_MODE=2 + MGPU_UI8=1）
if not defined MGPU_UI_OFF set "MGPU_UI_OFF=1"
if not defined MGPU_TAG_HUDLESS set "MGPU_TAG_HUDLESS=0"
if not defined MGPU_HUDLESS_LUT set "MGPU_HUDLESS_LUT=0"
if not defined MGPU_FSR_REGULATE set "MGPU_FSR_REGULATE=1"
if not defined MGPU_HAS_LIMITER set "MGPU_HAS_LIMITER=1"
rem ★ 2026-12-28: gpu_busy = 旧探针（2077 路径）；RE 每帧 5~7 次提交 → intercepts 门槛 8→4，
rem   busy/wall 门 0.50→0.35（限帧 wall=tick 时 18/40=0.45）
if not defined MGPU_K_CEIL_GPU_SRC set "MGPU_K_CEIL_GPU_SRC=probe"
if not defined MGPU_K_CEIL_GPU_IP_MIN set "MGPU_K_CEIL_GPU_IP_MIN=4"
if not defined MGPU_K_CEIL_GPU_BOUND set "MGPU_K_CEIL_GPU_BOUND=0.35"
rem ★ 2026-12-28: verify/升档改用 exec 口径
if not defined MGPU_K_CEIL_VERIFY set "MGPU_K_CEIL_VERIFY=off"
if not defined MGPU_K_CEIL_UNDER_SLOW_MS set "MGPU_K_CEIL_UNDER_SLOW_MS=1500"
if not defined MGPU_K_CEIL_GPU_ONLY set "MGPU_K_CEIL_GPU_ONLY=1"
set "MGPU_CREDIT=1"
if not defined MGPU_MFG_PORT set "MGPU_MFG_PORT=1"
if not defined MGPU_PRESENT_OWNER set "MGPU_PRESENT_OWNER=ours"
if not defined MGPU_PRESENT_OWNER_K set "MGPU_PRESENT_OWNER_K=4"
set "MGPU_OWN_COPY_Q=1"
if not defined MGPU_OWN_UI_MODE set "MGPU_OWN_UI_MODE=1"
if not defined MGPU_ADAPTER set "MGPU_ADAPTER=0"
rem PRAGMATA (RE Engine): SL does SR+FG -> SL tag lane / sl FG lane
if not defined MGPU_FG_LANE set "MGPU_FG_LANE=sl"
if not defined MGPU_FG_MODEL set "MGPU_FG_MODEL=auto"
rem PRAGMATA depth is reversed-Z (DLSS flags 0x3191 InvertedDepth) -> INVERTED_DEPTH
if not defined MGPU_OWN_DEPTH_INV set "MGPU_OWN_DEPTH_INV=1"
rem JITTERED_MV=1 makes libxess_fg Execute return -3 on UE -- keep it 0.
if not defined MGPU_OWN_JITTERED_MV set "MGPU_OWN_JITTERED_MV=0"
if not defined MGPU_OWN_DIAG set "MGPU_OWN_DIAG=1"
if not defined MGPU_OWN_MAXLAT set "MGPU_OWN_MAXLAT=3"
if not defined MGPU_OWN_PRESENT_SYNC set "MGPU_OWN_PRESENT_SYNC=1"
set "MGPU_OWN_PACE=0"
set "MGPU_OWN_EXEC_SEP_LIST=0"
if not defined MGPU_PF_DEPTH set "MGPU_PF_DEPTH=3"
if not defined MGPU_PF_DEPTH_MAX set "MGPU_PF_DEPTH_MAX=3"
if not defined MGPU_HOST_PREFETCH set "MGPU_HOST_PREFETCH=1"
set "MGPU_DEV_D3DCOMPILE=0"
if not defined MGPU_FR_CODEC set "MGPU_FR_CODEC=1"
if not defined MGPU_MV_IMPL set "MGPU_MV_IMPL=fr_direct"
if not defined MGPU_DP_IMPL set "MGPU_DP_IMPL=fr_direct"
if not defined MGPU_UI_PROTO set "MGPU_UI_PROTO=codec"
if not defined MGPU_UI_IMPL set "MGPU_UI_IMPL=fr_direct"
if not defined MGPU_MV_SCALE_PCT set "MGPU_MV_SCALE_PCT=100"
if not defined MGPU_DEPTH_FP16 set "MGPU_DEPTH_FP16=1"
if not defined MGPU_HOST_SECS set "MGPU_HOST_SECS=300"
> "%MGPU_LOG_DIR%\env_cons_pragmata.txt" echo FR=%MGPU_FR_CODEC% MV=%MGPU_MV_IMPL% DP=%MGPU_DP_IMPL% UI=%MGPU_UI_PROTO%/%MGPU_UI_IMPL% PCT=%MGPU_MV_SCALE_PCT% FP16=%MGPU_DEPTH_FP16% K=%MGPU_HOST_FG_K% D11=%MGPU_COLOUR_D11% LUT=%MGPU_LUT_EVERY% FGLANE=%MGPU_FG_LANE% FGMODEL=%MGPU_FG_MODEL% DEPTHINV=%MGPU_OWN_DEPTH_INV% JITMV=%MGPU_OWN_JITTERED_MV%

pushd "%BIN%"
if not defined MGPU_CONS_APPEND if exist "%LOG%" del /q "%LOG%" >nul 2>&1
set "RC=0"
:cons_loop
mgpu_vrr_host.exe >> "%LOG%" 2>&1
set "RC=%errorlevel%"
if not "%RC%"=="42" goto cons_done
echo [consumer] layout change -^> restarting consumer (rc=42) >> "%LOG%"
goto cons_loop
:cons_done
popd
echo exit=%RC% >> "%LOG%"
echo [consumer] exit=%RC%  log=%LOG%
exit /b 0
