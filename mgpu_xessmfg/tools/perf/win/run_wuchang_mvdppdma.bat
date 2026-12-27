@echo off
chcp 65001 >nul
setlocal EnableExtensions
cd /d "%~dp0"
rem ============================================================
rem  run_wuchang_mvdppdma.bat [tag] [seconds]  -- MAIN Wuchang real-machine entry
rem  Mirrors run_2077_mvdppdma.bat (2026-12-25 final config):
rem    tag=auto (default): DMA full on (COLOUR_DMA=1 MVDP_DMA=1 PACKED=1)
rem    + V29 split fence (MGPU_STREAM_FENCE=1) + auto k (CeilingSelector,
rem    START_K=2, warmup 2000), NO producer phase PLL, NO chain trim.
rem    Default secs=120 (Wuchang: 120-180s recommended).
rem  A/B tags: auto_ll auto_ll1 auto_nd auto_cd auto_cdma auto_notrim
rem            auto_pll auto_tear | fixed: k2 k3 fr m3
rem  Wuchang is launched via Steam; producer MGPU_* go to the game-dir
rem  mgpu_shim.ini (prod_wuchang_inst.bat), consumer env stays in the bats.
rem  optional env before running: set MGPU_TX_Q_PRIO=0
rem ============================================================
set "TAG=%~1"
if "%TAG%"=="" set "TAG=auto"
set "SECS=%~2"
if "%SECS%"=="" set "SECS=120"
rem tag -> DMA env (external env wins; same mapping as 2077 launchers)
call "%~dp0wuchang_tag_env.bat" %TAG%
rem keep WGC/Flip/Pacing traces off like run_2077_mvdppdma (override via env)
if not defined MGPU_WGC_TRACE set "MGPU_WGC_TRACE=0"
if not defined MGPU_FLIP_TRACE set "MGPU_FLIP_TRACE=0"
if not defined MGPU_PACING_TRACE set "MGPU_PACING_TRACE=0"
echo ============================================================
echo  [wuchang_mvdppdma] MGPU_COLOUR_DMA=%MGPU_COLOUR_DMA% MGPU_COLOUR_DIRECT=%MGPU_COLOUR_DIRECT% MGPU_MVDP_DMA=%MGPU_MVDP_DMA% PACKED=%MGPU_COLOUR_PACKED% tag=%TAG% secs=%SECS%
echo  logs: %~dp0logs\instwuchang_%TAG%
echo  expect: [split] enc mv/dp ~0.3ms col ~0.9ms; pair2=100pct, fail_dma 0; k auto (start 2), out_meas ~120 (or monitor rate)
echo  note  : Wuchang producer config is written to <Wuchang>\mgpu_shim.ini; starts via Steam
echo ============================================================
echo.
call "%~dp0run_wuchang_inst.bat" %TAG% %SECS%
if errorlevel 1 (
  echo.
  echo [wuchang_mvdppdma] run_wuchang_inst returned errorlevel %errorlevel%
  pause
)
exit /b %errorlevel%
