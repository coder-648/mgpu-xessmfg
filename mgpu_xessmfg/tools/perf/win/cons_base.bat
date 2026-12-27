@echo off
rem ==== harness B: real consumer, game mode against fr_harness.exe's window ====
setlocal EnableExtensions
set "TEST=E:\mgpu_trackb_test"
set "BIN=%TEST%\bin"
set "LOGS=%TEST%\logs"
if not exist "%LOGS%" mkdir "%LOGS%"
if not defined MGPU_LOG_DIR set "MGPU_LOG_DIR=%LOGS%"
set "LOG=%MGPU_LOG_DIR%\harness_consumer.log"
set "MGPU_RUN_TAG=harness"

taskkill /F /IM mgpu_vrr_host.exe >nul 2>&1

set "MGPU_HOST_SOURCE=game"
set "MGPU_GAME_EXE=fr_harness.exe"
set "MGPU_HOST_FG=1"
set "MGPU_HOST_FG_MV=1"
set "MGPU_HOST_FAKE_MV=0"
set "MGPU_HOST_FG_LOG=1"
set "MGPU_HOST_CHAIN=desc"
rem 2026-12-13: 0=8d704e096001 (1X->MEASURE->RUN)800c975e56fa5b9a6863
if not defined MGPU_HOST_FG_K set "MGPU_HOST_FG_K=0"
if not defined MGPU_HOST_BUFFERS set "MGPU_HOST_BUFFERS=12"
set "MGPU_FG_MAXLAT=11"
set "MGPU_HOST_WAITABLE=1"
set "MGPU_HOST_TEARING_FLAG=0"
set "MGPU_HOST_CLICK_THROUGH=0"
set "MGPU_HOST_INPUT_FORWARD=0"
set "MGPU_VRR_PRESENT=1"
if not defined MGPU_V4_H_EQ_C set "MGPU_V4_H_EQ_C=1"
set "MGPU_FLIP_ANCHOR=0"
set "MGPU_VRR_POLICY_DRIVE=0"
set "MGPU_K_BAND_VSYNC=1"
if not defined MGPU_PF_THREAD set "MGPU_PF_THREAD=0"
if not defined MGPU_PACER set "MGPU_PACER=0"
set "MGPU_FRAME_METER=0"
set "MGPU_SW_CPU_PACE=0"
set "MGPU_FLIP_QUEUE=0"
set "MGPU_XEFG_PACING=self"
set "MGPU_FLIP_METER=sw"
set "MGPU_SW_VARIANCE=0"
rem VERIFY: Map(READ) blocking test - only 1/8 frames read the marker
rem perf: prod marker off -> skip per-frame marker sync-Map (dr 9.4ms -> 0.9ms)
rem marker read: pair WGC colour with producer frame_id (stamped by prod_base MGPU_MARKER=1);
rem LAGMARK=1 = copy marker now, Map last frame (no sync-Map stall)
if not defined MGPU_MARKER_READ set "MGPU_MARKER_READ=1"
rem ★ 2026-12-19：颜色默认回 WGC；LAGMARK=0 低延迟路径（bench 实测少 1 帧：34ms vs 98ms）
if not defined MGPU_COLOUR_PROTO set "MGPU_COLOUR_PROTO=wgc"
if not defined MGPU_WGC_LAGMARK set "MGPU_WGC_LAGMARK=0"
rem perf: SRV straight on the shared colour texture (skip 66MB local CopyResource; validated on bench)
if not defined MGPU_COLOUR_DIRECT_SRV set "MGPU_COLOUR_DIRECT_SRV=1"
set "MGPU_FSR_REGULATE=1"
set "MGPU_HAS_LIMITER=1"
set "MGPU_CREDIT=1"
if not defined MGPU_MFG_PORT set "MGPU_MFG_PORT=1"
if not defined MGPU_PRESENT_OWNER set "MGPU_PRESENT_OWNER=ours"
if not defined MGPU_PRESENT_OWNER_K set "MGPU_PRESENT_OWNER_K=4"
set "MGPU_OWN_COPY_Q=1"
set "MGPU_OWN_UI_MODE=1"
set "MGPU_OWN_DIAG=1"
set "MGPU_OWN_MAXLAT=3"
rem 2026-12-13: sync=0 => Present(0,0) 不阻塞 => 批内 k 帧 2.4ms 全放（RTSS 0->200->0）
set "MGPU_OWN_PRESENT_SYNC=1"
set "MGPU_OWN_PACE=0"
set "MGPU_OWN_EXEC_SEP_LIST=0"
if not defined MGPU_PF_DEPTH set "MGPU_PF_DEPTH=1"
set "MGPU_HOST_PREFETCH=1"
rem 2026-12-13: 发布口径 —— 一律用构建期 CSO，禁止运行时 D3DCompile
set "MGPU_DEV_D3DCOMPILE=0"
if not defined MGPU_FR_CODEC set "MGPU_FR_CODEC=d"
rem 2026-12-13: overlay 向右下偏移 8px，防止全屏 TOPMOST 把 WGC 源窗口遮死
rem 2026-12-13: 与 harness 窗口并排（harness 3086x1746@0,0 -> 左侧可见）
set "MGPU_HOST_OVERLAY_INSET=0"
set "MGPU_HOST_WIN_X=1980"
set "MGPU_HOST_WIN_Y=0"
set "MGPU_HOST_WIN_W=1800"
set "MGPU_HOST_WIN_H=1000"
rem A/B: fxc prebuilt CSO (same source as lock_frame) instead of runtime D3DCompile
if not defined MGPU_FR_CSO_DIR set "MGPU_FR_CSO_DIR=E:\mgpu_trackb_test\bench\cso"
rem A/B: decode 记录进 prep 队列（对齐 lock_frame），不用独立 FrJobQ
set "MGPU_FR_INLINE=1"
if not defined MGPU_HOST_SECS set "MGPU_HOST_SECS=300"


pushd "%BIN%"
mgpu_vrr_host.exe > "%LOG%" 2>&1
set "RC=%errorlevel%"
popd
echo exit=%RC% >> "%LOG%"
echo [consumer] exit=%RC%
exit /b 0
