@echo off
rem ==== FG data-validity bench producer: harness + FRESH bin producer DLL ====
rem   (mirrors prod_base defaults, but NEVER overwrites bench\xess_mfg_producer.dll
rem    from the old CP2077 deploy dir: always copies the just-built bin DLL)
setlocal EnableExtensions
set "TEST=E:\mgpu_trackb_test"
set "GAME_DIR=E:\SteamLibrary\steamapps\common\Cyberpunk 2077\bin\x64"
if not exist "%TEST%\bin\xess_mfg_producer.dll" (echo [FAIL] missing bin producer & exit /b 1)
copy /y "%TEST%\bin\xess_mfg_producer.dll" "%TEST%\bench\" >nul
if exist "%GAME_DIR%" (cd /d "%GAME_DIR%") else (cd /d "%TEST%\bench")
if not defined MGPU_LOG_DIR set "MGPU_LOG_DIR=%TEST%\logs"
if not defined MGPU_TRANSPORT set "MGPU_TRANSPORT=codec"
if not defined MGPU_CODEC set "MGPU_CODEC=1"
if not defined MGPU_UI_PATCH set "MGPU_UI_PATCH=1"
if not defined MGPU_MARKER set "MGPU_MARKER=0"
if not defined MGPU_FR_CODEC set "MGPU_FR_CODEC=1"
if not defined MGPU_PACE set "MGPU_PACE=1"
if not defined MGPU_PACE_HEADROOM set "MGPU_PACE_HEADROOM=0"
if not defined MGPU_RECORD_COPY set "MGPU_RECORD_COPY=1"
if not defined MGPU_XM_SLOTS set "MGPU_XM_SLOTS=16"
if not defined MGPU_CREDIT set "MGPU_CREDIT=0"
if not defined MGPU_DEV_D3DCOMPILE set "MGPU_DEV_D3DCOMPILE=0"
set "MGPU_CANONICAL_BISECT=0"
set "N=%~1"
if "%N%"=="" set "N=1800"
"%TEST%\bench\fr_harness.exe" --frames %N%
exit /b %errorlevel%
