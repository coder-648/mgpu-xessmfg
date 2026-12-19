@echo off
rem ==== harness A: fake fakerFG + SHIPPED producer DLL, run FROM THE GAME DIR ====
rem   canonical transport needs shaders\codec_encode*.cso; fr codec needs fr_codec.hlsl
rem   usage: _fr_harness_run.bat [frames]
cd /d "E:\SteamLibrary\steamapps\common\Cyberpunk 2077\bin\x64"
if not defined MGPU_LOG_DIR set "MGPU_LOG_DIR=E:\mgpu_trackb_test\logs"
if not defined MGPU_TRANSPORT set "MGPU_TRANSPORT=codec"
set "MGPU_CANONICAL_BISECT=0"
set "MGPU_CODEC=1"
if not defined MGPU_UI_PATCH set "MGPU_UI_PATCH=1"
if not defined MGPU_MARKER set "MGPU_MARKER=1"
if not defined MGPU_FR_CODEC set "MGPU_FR_CODEC=d"
set "MGPU_PACE=1"
set "MGPU_PACE_HEADROOM=0"
if not defined MGPU_RECORD_COPY set "MGPU_RECORD_COPY=2"
rem 2026-12-13: 允许外部覆盖（跨卡链路对照实验用）
if not defined MGPU_XM_SLOTS set "MGPU_XM_SLOTS=16"
set "MGPU_CREDIT=1"
rem 2026-12-13: 发布口径 —— 一律用构建期 CSO，禁止运行时 D3DCompile
set "MGPU_DEV_D3DCOMPILE=0"

rem LoadLibrary searches the app dir first -> keep bench copy in sync every run
copy /y "E:\SteamLibrary\steamapps\common\Cyberpunk 2077\bin\x64\xess_mfg_producer.dll" "E:\mgpu_trackb_test\bench\" >nul

set "N=%~1"
if "%N%"=="" set "N=1200"
if defined MGPU_HARNESS_DATA (E:\mgpu_trackb_test\bench\fr_harness.exe --frames %N% --data "%MGPU_HARNESS_DATA%") else (E:\mgpu_trackb_test\bench\fr_harness.exe --frames %N%)
exit /b 0
