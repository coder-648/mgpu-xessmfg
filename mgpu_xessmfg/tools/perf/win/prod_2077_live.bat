@echo off
chcp 65001 >nul
setlocal EnableExtensions
cd /d "%~dp0"
rem ============================================================================
rem  prod_2077_live.bat [-- no args]
rem    2026-12-27: CP2077 live producer config (Steam launch, producer autolaunch).
rem      Steam-launched games do not inherit launcher env -> merge every producer
rem      MGPU_* key into <CP2077 bin\x64>\mgpu_shim.ini (env > ini > default).
rem      Enables event bus + producer-side consumer supervisor autolaunch:
rem        MGPU_FG_BUS=1, MGPU_FG_SUP_AUTOLAUNCH=1,
rem        MGPU_FG_SUP_LAUNCHER=cons_2077_launch.bat
rem      Producer config = 2077 auto (DMA full on, packed colour, split fence).
rem      Logs: logs\inst2077_live\prod
rem      Set PROD_NO_LAUNCH=1 to only write ini (start CP2077 from Steam).
rem ============================================================================
set "TAG=live"
set "RUN=%~dp0logs\inst2077_live\prod"
if not exist "%RUN%" mkdir "%RUN%"
set "MGPU_LOG_DIR=%RUN%"
set "GAME=E:\SteamLibrary\steamapps\common\Cyberpunk 2077\bin\x64"
set "EXE=%GAME%\Cyberpunk2077.exe"
set "SHIM_INI=%GAME%\mgpu_shim.ini"
set "STEAM_EXE=F:\steam\steam.exe"
set "STEAM_APPID=1091500"
if not exist "%EXE%" (echo [FAIL] CP2077 exe not found: %EXE% & pause & exit /b 1)
if not exist "%SHIM_INI%" (
  > "%SHIM_INI%" echo ; CP2077 shim/producer env for Steam launch - precedence: env, then mgpu_shim.ini, then default
)
set "PY="
if exist "G:\Python\Python310\python.exe" set "PY=G:\Python\Python310\python.exe"
if not defined PY (
  for /f "delims=" %%I in ('where python 2^>nul') do if not defined PY set "PY=%%I"
)
if not defined PY (echo [FAIL] python.exe not found & pause & exit /b 1)

rem ---- tag=live producer/consumer shared env (2077 auto: DMA full on) ----
if not defined MGPU_COLOUR_DMA set "MGPU_COLOUR_DMA=1"
if not defined MGPU_COLOUR_DIRECT set "MGPU_COLOUR_DIRECT=0"
if not defined MGPU_COLOUR_PACKED set "MGPU_COLOUR_PACKED=1"
if not defined MGPU_MVDP_DMA set "MGPU_MVDP_DMA=1"
rem ---- bus / FG pacing tunables (env overrides) ----
if not defined MGPU_FG_BUS set "MGPU_FG_BUS=1"
if not defined MGPU_FG_ON_QUIET_MS set "MGPU_FG_ON_QUIET_MS=600"
if not defined MGPU_FG_EVIDENCE_TIMEOUT_MS set "MGPU_FG_EVIDENCE_TIMEOUT_MS=1500"
if not defined MGPU_FG_OFF_GRACE_MS set "MGPU_FG_OFF_GRACE_MS=1500"
if not defined MGPU_FG_STANDBY_TEARDOWN_MS set "MGPU_FG_STANDBY_TEARDOWN_MS=20000"
rem ---- producer autolaunch (must point at cons_2077_launch.bat) ----
set "MGPU_FG_SUP_AUTOLAUNCH=1"
set "MGPU_FG_SUP_LAUNCHER=%~dp0cons_2077_launch.bat"

set "BK=%RUN%\mgpu_shim_before.ini"
"%PY%" -u "%~dp0pbz_shim_ini.py" set "%SHIM_INI%" ^
 "MGPU_TRANSPORT=codec" "MGPU_CODEC=1" "MGPU_FR_CODEC=1" ^
 "MGPU_MV_IMPL=fr_direct" "MGPU_DP_IMPL=fr_direct" ^
 "MGPU_UI_PROTO=codec" "MGPU_UI_IMPL=fr_direct" ^
 "MGPU_MV_SCALE_PCT=100" "MGPU_UI_SPARSE=0" "MGPU_DEPTH_FP16=1" ^
 "MGPU_MARKER=0" "MGPU_PACE=1" "MGPU_PACE_HEADROOM=0" "MGPU_CREDIT=0" ^
 "MGPU_RECORD_COPY=1" "MGPU_COLOUR_POST_PRESENT=1" "MGPU_XM_SLOTS=16" ^
 "MGPU_DEV_D3DCOMPILE=0" "MGPU_STREAM_FENCE=1" ^
 "MGPU_COLOUR_DMA=%MGPU_COLOUR_DMA%" "MGPU_COLOUR_DIRECT=%MGPU_COLOUR_DIRECT%" ^
 "MGPU_COLOUR_PACKED=%MGPU_COLOUR_PACKED%" "MGPU_MVDP_DMA=%MGPU_MVDP_DMA%" ^
 "MGPU_LIM_WAIT_PHASE=reflex" ^
 "MGPU_FG_BUS=%MGPU_FG_BUS%" ^
 "MGPU_FG_ON_QUIET_MS=%MGPU_FG_ON_QUIET_MS%" ^
 "MGPU_FG_EVIDENCE_TIMEOUT_MS=%MGPU_FG_EVIDENCE_TIMEOUT_MS%" ^
 "MGPU_FG_OFF_GRACE_MS=%MGPU_FG_OFF_GRACE_MS%" ^
 "MGPU_FG_STANDBY_TEARDOWN_MS=%MGPU_FG_STANDBY_TEARDOWN_MS%" ^
 "MGPU_FG_SUP_AUTOLAUNCH=%MGPU_FG_SUP_AUTOLAUNCH%" ^
 "MGPU_FG_SUP_LAUNCHER=%MGPU_FG_SUP_LAUNCHER%" ^
 "MGPU_LOG_DIR=%RUN%" "MGPU_GPU_PROBE=1" ^
 "MGPU_GPU_PROBE_CSV=%RUN%\gpu_busy_2077.csv" ^
 "MGPU_REFLEX_LOG=%RUN%\reflex_sleep.csv" ^
 "MGPU_PCL_TRACE=%RUN%\reflex_markers.csv" ^
 "MGPU_LIM_TRACE=%RUN%\lim_trace.csv" ^
 "MGPU_PROD_EVENTS=%RUN%\events_producer.csv" ^
 "MGPU_PRESENT_TRACE=%RUN%\present_trace.csv" ^
 --backup "%BK%"
if errorlevel 1 (echo [FAIL] mgpu_shim.ini update failed & pause & exit /b 1)
copy /y "%SHIM_INI%" "%RUN%\mgpu_shim_effective.ini" >nul 2>&1
> "%RUN%\env_prod_2077_live.txt" echo TAG=%TAG% COLOUR_DMA=%MGPU_COLOUR_DMA% COLOUR_DIRECT=%MGPU_COLOUR_DIRECT% COLOUR_PACKED=%MGPU_COLOUR_PACKED% MVDP_DMA=%MGPU_MVDP_DMA% STREAM_FENCE=1 FG_BUS=%MGPU_FG_BUS% AUTOLAUNCH=%MGPU_FG_SUP_AUTOLAUNCH%
if /I "%PROD_NO_LAUNCH:~0,1%"=="1" (
  echo [OK] CP2077 mgpu_shim.ini updated; start Cyberpunk 2077 from Steam manually.
  exit /b 0
)
if not exist "%STEAM_EXE%" (echo [FAIL] steam.exe not found: %STEAM_EXE% & pause & exit /b 1)
start "" "%STEAM_EXE%" -applaunch %STEAM_APPID%
echo [OK] CP2077 launch requested via Steam (appid=%STEAM_APPID%); logs to %RUN%
exit /b 0
