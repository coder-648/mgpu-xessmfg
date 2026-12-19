@echo off
chcp 65001 >nul
setlocal EnableExtensions
rem ============================================================
rem  cons_2077.bat -- mgpu_vrr_host consumer for CP2077 (4K DLAA, 100% MV/DP, UI sparse, auto k)
rem  usage: game running in heavy scene with DLSS FG ON -> run this bat
rem ============================================================
set "TEST=%~dp0"
set "BIN=%TEST%bin"
if not defined MGPU_LOG_DIR set "MGPU_LOG_DIR=%TEST%logs\game2077"
if not exist "%MGPU_LOG_DIR%" mkdir "%MGPU_LOG_DIR%"
set "LOG=%MGPU_LOG_DIR%\game2077_consumer.log"
set "MGPU_RUN_TAG=game2077"
taskkill /F /IM mgpu_vrr_host.exe >nul 2>&1
timeout /t 1 /nobreak >nul
if not exist "%BIN%\mgpu_vrr_host.exe" (echo [FAIL] %BIN%\mgpu_vrr_host.exe missing & pause & exit /b 1)

set "MGPU_HOST_SOURCE=game"
set "MGPU_GAME_EXE=Cyberpunk2077.exe"
set "MGPU_HOST_FG=1"
set "MGPU_HOST_FG_MV=1"
set "MGPU_HOST_FAKE_MV=0"
set "MGPU_HOST_FG_LOG=1"
set "MGPU_HOST_CHAIN=desc"
if not defined MGPU_HOST_FG_K set "MGPU_HOST_FG_K=0"
if not defined MGPU_HOST_BUFFERS set "MGPU_HOST_BUFFERS=6"
set "MGPU_FG_MAXLAT=11"
set "MGPU_HOST_WAITABLE=1"
set "MGPU_HOST_TEARING_FLAG=0"
set "MGPU_HOST_CLICK_THROUGH=1"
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
if not defined MGPU_HUDLESS_LUT set "MGPU_HUDLESS_LUT=1"
set "MGPU_FSR_REGULATE=1"
set "MGPU_HAS_LIMITER=1"
set "MGPU_CREDIT=1"
set "MGPU_MFG_PORT=1"
if not defined MGPU_PRESENT_OWNER set "MGPU_PRESENT_OWNER=ours"
set "MGPU_PRESENT_OWNER_K=4"
set "MGPU_OWN_COPY_Q=1"
set "MGPU_OWN_UI_MODE=1"
set "MGPU_OWN_DEPTH_INV=1"
set "MGPU_OWN_DIAG=1"
if not defined MGPU_OWN_MAXLAT set "MGPU_OWN_MAXLAT=3"
set "MGPU_OWN_PRESENT_SYNC=1"
set "MGPU_OWN_PACE=0"
set "MGPU_OWN_EXEC_SEP_LIST=0"
if not defined MGPU_PF_DEPTH set "MGPU_PF_DEPTH=1"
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
> "%MGPU_LOG_DIR%\env_cons_2077.txt" echo FR=%MGPU_FR_CODEC% MV=%MGPU_MV_IMPL% DP=%MGPU_DP_IMPL% UI=%MGPU_UI_PROTO%/%MGPU_UI_IMPL% PCT=%MGPU_MV_SCALE_PCT% FP16=%MGPU_DEPTH_FP16% K=%MGPU_HOST_FG_K% D11=%MGPU_COLOUR_D11% LUT=%MGPU_LUT_EVERY%

pushd "%BIN%"
mgpu_vrr_host.exe > "%LOG%" 2>&1
set "RC=%errorlevel%"
popd
echo exit=%RC% >> "%LOG%"
echo [consumer] exit=%RC%  log=%LOG%
exit /b 0
