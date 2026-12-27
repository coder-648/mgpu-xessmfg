@echo off
chcp 65001 >nul
setlocal EnableExtensions
rem ============================================================================
rem  prod_pragmata_live.bat [-- no args]
rem    2026-12-27: PRAGMATA (RE Engine) live producer config (producer autolaunch).
rem      RE Engine loads DLL/ini from E:\PRAGMATA\_storage_\ (process-level redirect):
rem      every file (dxgi.dll / nvngx_dlssg.dll / fakerFG.dll / producer / shaders /
rem      fr_codec.* / mgpu_shim.ini) is deployed and written to BOTH
rem        E:\PRAGMATA\ and E:\PRAGMATA\_storage_\.
rem      Mirrors prod_pbz_live / prod_khazan_live (auto tag: DMA full on, packed
rem      colour, split fence, SL tag-lane compat) + bus / autolaunch keys.
rem      RE Engine / PRAGMATA SL notes (docs/findings/FG_INPUT_V13_PRAGMATA.md):
rem        - SL does SR + FG -> FG lane = sl; tags: MV(1) DEPTH(0, validUntilEvaluate)
rem          SCALING_OUTPUT(4, colour) SCALING_INPUT(3) EXPOSURE(13); no HUDlessColor.
rem        - sl.const gives a real projection matrix (non-Unreal path); DO NOT set
rem          MGPU_FORCE_UNREAL.
rem        - mvecScale=(1,1) placeholder; MV values are UV -> publish mv_scale =
rem          mvecScale * MV texture width (shim handles it).
rem      Logs: logs\instpragmata_live\prod
rem      Set PROD_NO_LAUNCH=1 to only write ini (start PRAGMATA.exe manually).
rem ============================================================================
set "TAG=live"
set "RUN=%~dp0logs\instpragmata_live\prod"
if not exist "%RUN%" mkdir "%RUN%"
set "MGPU_LOG_DIR=%RUN%"

set "GAME=E:\PRAGMATA"
set "STORAGE=%GAME%\_storage_"
set "EXE=%GAME%\PRAGMATA.exe"
set "SHIM_INI=%GAME%\mgpu_shim.ini"
set "SHIM_INI2=%STORAGE%\mgpu_shim.ini"
if not exist "%EXE%" (echo [FAIL] PRAGMATA exe not found: %EXE% & pause & exit /b 1)
if not exist "%STORAGE%" (echo [FAIL] PRAGMATA _storage_ not found: %STORAGE% & pause & exit /b 1)
if not exist "%SHIM_INI%" (
  > "%SHIM_INI%" echo ; PRAGMATA shim producer env - precedence env then mgpu_shim.ini then default
)

set "PY="
if exist "G:\Python\Python310\python.exe" set "PY=G:\Python\Python310\python.exe"
if not defined PY (
  for /f "delims=" %%I in ('where python 2^>nul') do if not defined PY set "PY=%%I"
)
if not defined PY (echo [FAIL] python.exe not found & pause & exit /b 1)

rem ---- tag -> DMA env (shared with consumer; external env wins) ----
call "%~dp0pragmata_tag_env.bat" auto

rem ---- producer transport / codec (same as prod_pbz_live / prod_khazan_live) ----
set "MGPU_TRANSPORT=codec"
set "MGPU_CODEC=1"
set "MGPU_FR_CODEC=1"
set "MGPU_MV_IMPL=fr_direct"
set "MGPU_DP_IMPL=fr_direct"
set "MGPU_UI_PROTO=codec"
set "MGPU_UI_IMPL=fr_direct"
set "MGPU_MV_SCALE_PCT=100"
set "MGPU_UI_SPARSE=0"
rem ★ 2026-12-28 定论：双卡不做 UI 合成 → UI 槽不再传 UI 原图（保留 MGPU_UI8 开关做实验）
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
rem ---- PRAGMATA / RE Engine SL tag-lane compat ----
set "MGPU_SL_TAG_LANE=1"
set "MGPU_FAKE_SL_PLAYER=1"
set "MGPU_STRIP_DLSSG=1"
set "MGPU_SL_REQUIRE_HUDLESS=0"
set "MGPU_SL_IGNORE_EVAL_TAGS=0"
set "MGPU_SL_HUDLESS_SNAPSHOT=0"
set "MGPU_SL_CP_HUDLESS_UAV=0"
rem PRAGMATA has a real SCALING_OUTPUT_COLOR tag -> do not substitute HUDless
set "MGPU_SL_HUDLESS_AS_COLOUR=0"
rem probe: first 16 SL tags (type/fmt/size/state/lifecycle) once
rem depth->R32 convert on OUR queue (RE Engine calls slSetTag inside a render pass)
if not defined MGPU_DEPTH_CONVERT_OWN_QUEUE set "MGPU_DEPTH_CONVERT_OWN_QUEUE=1"
rem ★★ 2026-12-27: auto-k supply/budget now uses DXGK per-process GPU busy (engine independent;
rem   gdi32!D3DKMTQueryStatistics PROCESS_NODE.RunningTime). No probe-shape heuristics needed.
rem slipfast still needs 2 consecutive low windows (a single late batch must not ratchet k).
if not defined MGPU_GPU_BUSY_DXGK set "MGPU_GPU_BUSY_DXGK=1"
if not defined MGPU_SL_MV_PROBE set "MGPU_SL_MV_PROBE=1"
rem ---- bus / FG pacing tunables (env overrides) ----
if not defined MGPU_FG_BUS set "MGPU_FG_BUS=1"
if not defined MGPU_FG_ON_QUIET_MS set "MGPU_FG_ON_QUIET_MS=600"
if not defined MGPU_FG_EVIDENCE_TIMEOUT_MS set "MGPU_FG_EVIDENCE_TIMEOUT_MS=1500"
if not defined MGPU_FG_OFF_GRACE_MS set "MGPU_FG_OFF_GRACE_MS=1500"
if not defined MGPU_FG_STANDBY_TEARDOWN_MS set "MGPU_FG_STANDBY_TEARDOWN_MS=20000"

rem ---- producer autolaunch (must point at cons_pragmata_launch.bat) ----
set "MGPU_FG_SUP_AUTOLAUNCH=1"
set "MGPU_FG_SUP_LAUNCHER=%~dp0cons_pragmata_launch.bat"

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
 "MGPU_SL_MV_PROBE=%MGPU_SL_MV_PROBE%" ^
 "MGPU_DEPTH_CONVERT_OWN_QUEUE=%MGPU_DEPTH_CONVERT_OWN_QUEUE%" ^
 "MGPU_GPU_BUSY_DXGK=%MGPU_GPU_BUSY_DXGK%" ^
 "MGPU_LIM_WAIT_PHASE=reflex" ^
 "MGPU_FG_BUS=%MGPU_FG_BUS%" ^
 "MGPU_FG_ON_QUIET_MS=%MGPU_FG_ON_QUIET_MS%" ^
 "MGPU_FG_EVIDENCE_TIMEOUT_MS=%MGPU_FG_EVIDENCE_TIMEOUT_MS%" ^
 "MGPU_FG_OFF_GRACE_MS=%MGPU_FG_OFF_GRACE_MS%" ^
 "MGPU_FG_STANDBY_TEARDOWN_MS=%MGPU_FG_STANDBY_TEARDOWN_MS%" ^
 "MGPU_FG_SUP_AUTOLAUNCH=%MGPU_FG_SUP_AUTOLAUNCH%" ^
 "MGPU_FG_SUP_LAUNCHER=%MGPU_FG_SUP_LAUNCHER%" ^
 "MGPU_LOG_DIR=%RUN%" "MGPU_GPU_PROBE=1" ^
 "MGPU_GPU_PROBE_CSV=%RUN%\gpu_busy_pragmata.csv" ^
 "MGPU_REFLEX_LOG=%RUN%\reflex_sleep.csv" ^
 "MGPU_PCL_TRACE=%RUN%\reflex_markers.csv" ^
 "MGPU_LIM_TRACE=%RUN%\lim_trace.csv" ^
 "MGPU_PROD_EVENTS=%RUN%\events_producer.csv" ^
 "MGPU_PRESENT_TRACE=%RUN%\present_trace.csv" ^
 --backup "%BK%"
if errorlevel 1 (echo [FAIL] mgpu_shim.ini update failed & pause & exit /b 1)
rem RE Engine reads files from _storage_ (process-level redirect) -> mirror the ini
copy /y "%SHIM_INI%" "%SHIM_INI2%" >nul 2>&1
if errorlevel 1 (echo [FAIL] copy mgpu_shim.ini to _storage_ failed & pause & exit /b 1)
copy /y "%SHIM_INI%" "%RUN%\mgpu_shim_effective.ini" >nul 2>&1
> "%RUN%\env_prod_pragmata_live.txt" echo TAG=%TAG% COLOUR_DMA=%MGPU_COLOUR_DMA% COLOUR_DIRECT=%MGPU_COLOUR_DIRECT% COLOUR_PACKED=%MGPU_COLOUR_PACKED% MVDP_DMA=%MGPU_MVDP_DMA% STREAM_FENCE=1 FG_BUS=%MGPU_FG_BUS% AUTOLAUNCH=%MGPU_FG_SUP_AUTOLAUNCH% SL_TAG_LANE=%MGPU_SL_TAG_LANE% FAKE_SL_PLAYER=%MGPU_FAKE_SL_PLAYER% HUDLESS_AS_COLOUR=%MGPU_SL_HUDLESS_AS_COLOUR% MV_PROBE=%MGPU_SL_MV_PROBE%
if /I "%PROD_NO_LAUNCH:~0,1%"=="1" (
  echo [OK] PRAGMATA mgpu_shim.ini updated ^(root + _storage_^); start PRAGMATA.exe manually.
  exit /b 0
)
start "" /D "%GAME%" "%EXE%"
echo [OK] PRAGMATA launch requested: %EXE%; logs to %RUN%
exit /b 0
