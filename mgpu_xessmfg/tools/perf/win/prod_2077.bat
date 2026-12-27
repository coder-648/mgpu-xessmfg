@echo off
chcp 65001 >nul
setlocal EnableExtensions
rem ============================================================
rem  prod_2077.bat -- launch CP2077 with current-best 100% MV/DP (UI patch/UI stream OFF)
rem  (producer DLL/fakerFG/shaders must be deployed by 02_deploy.bat first)
rem ============================================================
set "TEST=%~dp0"
set "GAME=E:\SteamLibrary\steamapps\common\Cyberpunk 2077\bin\x64"
set "EXE=%GAME%\Cyberpunk2077.exe"
if not exist "%EXE%" (echo [FAIL] game exe not found: %EXE% & pause & exit /b 1)
if not defined MGPU_LOG_DIR set "MGPU_LOG_DIR=%TEST%logs\game2077"
if not exist "%MGPU_LOG_DIR%" mkdir "%MGPU_LOG_DIR%"
set "MGPU_LOG_DIR=%MGPU_LOG_DIR%"
rem ---- transport / codec ----
set "MGPU_TRANSPORT=codec"
set "MGPU_CODEC=1"
rem ★ 2026-12-20：是否传 UI/颜色/MV/DP 均由消费者的 TransportPlan 决定（生产端只按 plan 提供）；
rem   消费者默认：ui 流 kStreamFlagOff（MGPU_OWN_UI_MODE=1 / MGPU_UI_OFF=1），颜色 wgc，MV/DP 100% fr_direct。
if not defined MGPU_FR_CODEC set "MGPU_FR_CODEC=1"
if not defined MGPU_MV_IMPL set "MGPU_MV_IMPL=fr_direct"
if not defined MGPU_DP_IMPL set "MGPU_DP_IMPL=fr_direct"
if not defined MGPU_UI_PROTO set "MGPU_UI_PROTO=codec"
if not defined MGPU_UI_IMPL set "MGPU_UI_IMPL=fr_direct"
if not defined MGPU_MV_SCALE_PCT set "MGPU_MV_SCALE_PCT=100"
if not defined MGPU_UI_SPARSE set "MGPU_UI_SPARSE=0"
if not defined MGPU_DEPTH_FP16 set "MGPU_DEPTH_FP16=1"
if not defined MGPU_MARKER set "MGPU_MARKER=1"
set "MGPU_PACE=1"
set "MGPU_PACE_HEADROOM=0"
set "MGPU_CREDIT=0"
set "MGPU_RECORD_COPY=1"
if not defined MGPU_XM_SLOTS set "MGPU_XM_SLOTS=16"
set "MGPU_DEV_D3DCOMPILE=0"
> "%MGPU_LOG_DIR%\env_prod_2077.txt" echo CODEC=%MGPU_CODEC% FR=%MGPU_FR_CODEC% MV=%MGPU_MV_IMPL% DP=%MGPU_DP_IMPL% UI=%MGPU_UI_PROTO%/%MGPU_UI_IMPL% PCT=%MGPU_MV_SCALE_PCT% FP16=%MGPU_DEPTH_FP16% MARKER=%MGPU_MARKER% SLOTS=%MGPU_XM_SLOTS%
start "" /D "%GAME%" "%EXE%"
echo [OK] Cyberpunk2077 launched; logs -> %MGPU_LOG_DIR%
echo next: load save (heavy scene), set 4K DLAA + DLSS Frame Generation ON, then run cons_2077.bat
exit /b 0
