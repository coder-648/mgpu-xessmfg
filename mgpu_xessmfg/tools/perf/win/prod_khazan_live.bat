@echo off
chcp 65001 >nul
setlocal EnableExtensions
rem ============================================================================
rem  prod_khazan_live.bat [-- no args]
rem    2026-12-27: Khazan (UE 4.27) live producer config (producer autolaunch).
rem      Mirrors prod_pbz_live.bat (auto tag: DMA full on, packed colour, split
rem      fence, UE SL tag-lane compat) + bus / autolaunch keys:
rem        MGPU_FG_BUS=1, MGPU_FG_SUP_AUTOLAUNCH=1,
rem        MGPU_FG_SUP_LAUNCHER=cons_khazan_launch.bat
rem      Khazan is UE 4.27 (SL only for DLSS-G, SR via game NGX; SL publishes
rem      DEPTH + MOTION_VECTORS + HUDLESS every frame) -> MGPU_FORCE_UNREAL=1 so
rem      the Unreal camera rules apply even if slInit reports engine=0.
rem      Logs: logs\instkhazan_live\prod
rem      Set PROD_NO_LAUNCH=1 to only write ini (start Khazan manually / KZ.exe).
rem ============================================================================
set "TAG=live"
set "RUN=%~dp0logs\instkhazan_live\prod"
if not exist "%RUN%" mkdir "%RUN%"
set "MGPU_LOG_DIR=%RUN%"

set "GAME=F:\The First Berserker Khazan\BBQ\Binaries\Win64"
set "EXE=%GAME%\BBQ-Win64-Shipping.exe"
set "SHIM_INI=%GAME%\mgpu_shim.ini"
if not exist "%EXE%" (echo [FAIL] Khazan exe not found: %EXE% & pause & exit /b 1)
if not exist "%SHIM_INI%" (
  > "%SHIM_INI%" echo ; Khazan shim producer env - precedence env then mgpu_shim.ini then default
)

set "PY="
if exist "G:\Python\Python310\python.exe" set "PY=G:\Python\Python310\python.exe"
if not defined PY (
  for /f "delims=" %%I in ('where python 2^>nul') do if not defined PY set "PY=%%I"
)
if not defined PY (echo [FAIL] python.exe not found & pause & exit /b 1)

rem ---- tag -> DMA env (shared with consumer; external env wins) ----
call "%~dp0khazan_tag_env.bat" auto

rem ---- producer transport / codec (same as prod_pbz_live.bat + prod_2077_live.bat) ----
set "MGPU_TRANSPORT=codec"
set "MGPU_CODEC=1"
set "MGPU_FR_CODEC=1"
set "MGPU_MV_IMPL=fr_direct"
set "MGPU_DP_IMPL=fr_direct"
set "MGPU_UI_PROTO=codec"
set "MGPU_UI_IMPL=fr_direct"
set "MGPU_MV_SCALE_PCT=100"
set "MGPU_UI_SPARSE=0"
set "MGPU_DEPTH_FP16=1"
set "MGPU_MARKER=0"
set "MGPU_PACE=1"
set "MGPU_PACE_HEADROOM=0"
set "MGPU_CREDIT=0"
set "MGPU_RECORD_COPY=1"
set "MGPU_COLOUR_POST_PRESENT=1"
set "MGPU_XM_SLOTS=16"
set "MGPU_DEV_D3DCOMPILE=0"
rem ---- V29 split fence (final default) ----
set "MGPU_STREAM_FENCE=1"
rem ---- Khazan / UE4 SL tag-lane compat (same family as prod_pbz_live) ----
set "MGPU_SL_TAG_LANE=1"
set "MGPU_FAKE_SL_PLAYER=1"
set "MGPU_STRIP_DLSSG=1"
set "MGPU_SL_REQUIRE_HUDLESS=0"
set "MGPU_SL_IGNORE_EVAL_TAGS=0"
set "MGPU_SL_HUDLESS_SNAPSHOT=0"
set "MGPU_SL_CP_HUDLESS_UAV=0"
set "MGPU_SL_HUDLESS_AS_COLOUR=1"
rem ---- UE 4.27: SL slInit may not report engine=eUnreal -> force Unreal rules ----
set "MGPU_FORCE_UNREAL=1"
rem ---- bus / FG pacing tunables (env overrides) ----
if not defined MGPU_FG_BUS set "MGPU_FG_BUS=1"
if not defined MGPU_FG_ON_QUIET_MS set "MGPU_FG_ON_QUIET_MS=600"
if not defined MGPU_FG_EVIDENCE_TIMEOUT_MS set "MGPU_FG_EVIDENCE_TIMEOUT_MS=1500"
if not defined MGPU_FG_OFF_GRACE_MS set "MGPU_FG_OFF_GRACE_MS=1500"
if not defined MGPU_FG_STANDBY_TEARDOWN_MS set "MGPU_FG_STANDBY_TEARDOWN_MS=20000"
rem ---- producer autolaunch (must point at cons_khazan_launch.bat) ----
set "MGPU_FG_SUP_AUTOLAUNCH=1"
set "MGPU_FG_SUP_LAUNCHER=%~dp0cons_khazan_launch.bat"

set "BK=%RUN%\mgpu_shim_before.ini"
"%PY%" -u "%~dp0pbz_shim_ini.py" del "%SHIM_INI%" MGPU_LIM_PHASE --backup "%BK%"
if errorlevel 1 (echo [FAIL] mgpu_shim.ini update ^(phase^) failed & pause & exit /b 1)

"%PY%" -u "%~dp0pbz_shim_ini.py" set "%SHIM_INI%" ^
 "MGPU_TRANSPORT=%MGPU_TRANSPORT%" "MGPU_CODEC=%MGPU_CODEC%" "MGPU_FR_CODEC=%MGPU_FR_CODEC%" ^
 "MGPU_MV_IMPL=%MGPU_MV_IMPL%" "MGPU_DP_IMPL=%MGPU_DP_IMPL%" ^
 "MGPU_UI_PROTO=%MGPU_UI_PROTO%" "MGPU_UI_IMPL=%MGPU_UI_IMPL%" ^
 "MGPU_MV_SCALE_PCT=%MGPU_MV_SCALE_PCT%" "MGPU_UI_SPARSE=%MGPU_UI_SPARSE%" ^
 "MGPU_DEPTH_FP16=%MGPU_DEPTH_FP16%" "MGPU_MARKER=%MGPU_MARKER%" ^
 "MGPU_PACE=%MGPU_PACE%" "MGPU_PACE_HEADROOM=%MGPU_PACE_HEADROOM%" "MGPU_CREDIT=%MGPU_CREDIT%" ^
 "MGPU_RECORD_COPY=%MGPU_RECORD_COPY%" "MGPU_COLOUR_POST_PRESENT=%MGPU_COLOUR_POST_PRESENT%" ^
 "MGPU_XM_SLOTS=%MGPU_XM_SLOTS%" "MGPU_DEV_D3DCOMPILE=%MGPU_DEV_D3DCOMPILE%" ^
 "MGPU_STREAM_FENCE=%MGPU_STREAM_FENCE%" ^
 "MGPU_COLOUR_DMA=%MGPU_COLOUR_DMA%" "MGPU_COLOUR_DIRECT=%MGPU_COLOUR_DIRECT%" ^
 "MGPU_COLOUR_PACKED=%MGPU_COLOUR_PACKED%" "MGPU_MVDP_DMA=%MGPU_MVDP_DMA%" ^
 "MGPU_SL_TAG_LANE=%MGPU_SL_TAG_LANE%" "MGPU_FAKE_SL_PLAYER=%MGPU_FAKE_SL_PLAYER%" ^
 "MGPU_STRIP_DLSSG=%MGPU_STRIP_DLSSG%" "MGPU_SL_REQUIRE_HUDLESS=%MGPU_SL_REQUIRE_HUDLESS%" ^
 "MGPU_SL_IGNORE_EVAL_TAGS=%MGPU_SL_IGNORE_EVAL_TAGS%" "MGPU_SL_HUDLESS_SNAPSHOT=%MGPU_SL_HUDLESS_SNAPSHOT%" ^
 "MGPU_SL_CP_HUDLESS_UAV=%MGPU_SL_CP_HUDLESS_UAV%" "MGPU_SL_HUDLESS_AS_COLOUR=%MGPU_SL_HUDLESS_AS_COLOUR%" ^
 "MGPU_FORCE_UNREAL=%MGPU_FORCE_UNREAL%" ^
 "MGPU_LIM_WAIT_PHASE=reflex" ^
 "MGPU_FG_BUS=%MGPU_FG_BUS%" ^
 "MGPU_FG_ON_QUIET_MS=%MGPU_FG_ON_QUIET_MS%" ^
 "MGPU_FG_EVIDENCE_TIMEOUT_MS=%MGPU_FG_EVIDENCE_TIMEOUT_MS%" ^
 "MGPU_FG_OFF_GRACE_MS=%MGPU_FG_OFF_GRACE_MS%" ^
 "MGPU_FG_STANDBY_TEARDOWN_MS=%MGPU_FG_STANDBY_TEARDOWN_MS%" ^
 "MGPU_FG_SUP_AUTOLAUNCH=%MGPU_FG_SUP_AUTOLAUNCH%" ^
 "MGPU_FG_SUP_LAUNCHER=%MGPU_FG_SUP_LAUNCHER%" ^
 "MGPU_LOG_DIR=%RUN%" "MGPU_GPU_PROBE=1" ^
 "MGPU_GPU_PROBE_CSV=%RUN%\gpu_busy_khazan.csv" ^
 "MGPU_REFLEX_LOG=%RUN%\reflex_sleep.csv" ^
 "MGPU_PCL_TRACE=%RUN%\reflex_markers.csv" ^
 "MGPU_LIM_TRACE=%RUN%\lim_trace.csv" ^
 "MGPU_PROD_EVENTS=%RUN%\events_producer.csv" ^
 "MGPU_PRESENT_TRACE=%RUN%\present_trace.csv" ^
 --backup "%BK%"
if errorlevel 1 (echo [FAIL] mgpu_shim.ini update failed & pause & exit /b 1)
copy /y "%SHIM_INI%" "%RUN%\mgpu_shim_effective.ini" >nul 2>&1
> "%RUN%\env_prod_khazan_live.txt" echo TAG=%TAG% COLOUR_DMA=%MGPU_COLOUR_DMA% COLOUR_DIRECT=%MGPU_COLOUR_DIRECT% COLOUR_PACKED=%MGPU_COLOUR_PACKED% MVDP_DMA=%MGPU_MVDP_DMA% STREAM_FENCE=1 FG_BUS=%MGPU_FG_BUS% AUTOLAUNCH=%MGPU_FG_SUP_AUTOLAUNCH% SL_TAG_LANE=%MGPU_SL_TAG_LANE% FAKE_SL_PLAYER=%MGPU_FAKE_SL_PLAYER% FORCE_UNREAL=%MGPU_FORCE_UNREAL%
if /I "%PROD_NO_LAUNCH:~0,1%"=="1" (
  echo [OK] Khazan mgpu_shim.ini updated; start Khazan manually ^(KZ.exe or BBQ-Win64-Shipping.exe^).
  exit /b 0
)
start "" /D "%GAME%" "%EXE%"
echo [OK] Khazan launch requested: %EXE%; logs to %RUN%
exit /b 0

if not defined MGPU_FG_STANDBY_TEARDOWN_MS set "MGPU_FG_STANDBY_TEARDOWN_MS=20000"
