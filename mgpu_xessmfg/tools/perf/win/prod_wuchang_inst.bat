@echo off
chcp 65001 >nul
setlocal EnableExtensions
rem ============================================================
rem  prod_wuchang_inst.bat [tag]
rem  Wuchang (UE5, Steam appid 2277560) producer setup + launch.
rem  Steam-launched games do NOT inherit launcher env, so every producer
rem  MGPU_* key is merged into <Wuchang dir>\mgpu_shim.ini (the shim/producer
rem  reads env > ini > default; here ini IS the config).
rem  Flow: write ini keys -> launch Wuchang through Steam (-applaunch 2277560).
rem  Set PROD_NO_LAUNCH=1 to only write the ini and start Wuchang from Steam
rem  manually afterwards.
rem  Also keeps Wuchang/UE5 SL tag-lane compat defaults (same as PBZ).
rem ============================================================
set "TAG=%~1"
if "%TAG%"=="" set "TAG=auto"
set "RUN=%~dp0logs\instwuchang_%TAG%\prod"
rem ---- 2026-12-27：事件总线 P 端点（MGPU_FG_BUS=1 → fakerFG 内 FgGovernor 走 P 状态机；默认 0=旧 FgLink 路径） ----
if not defined MGPU_FG_BUS set "MGPU_FG_BUS=0"
if not exist "%RUN%" mkdir "%RUN%"
set "MGPU_LOG_DIR=%RUN%"

set "GAME=D:\SteamLibrary\steamapps\common\Wuchang Fallen Feathers\Project_Plague\Binaries\Win64"
set "EXE=%GAME%\Project_Plague-Win64-Shipping.exe"
set "SHIM_INI=%GAME%\mgpu_shim.ini"
set "STEAM_EXE=F:\steam\steam.exe"
set "STEAM_APPID=2277560"
if not exist "%EXE%" (echo [FAIL] Wuchang exe not found: %EXE% & pause & exit /b 1)
if not exist "%SHIM_INI%" (
  > "%SHIM_INI%" echo ; Wuchang UE5 shim/producer env for Steam launch - precedence: env, then mgpu_shim.ini, then default
)

set "PY="
if exist "G:\Python\Python310\python.exe" set "PY=G:\Python\Python310\python.exe"
if not defined PY (
  for /f "delims=" %%I in ('where python 2^>nul') do if not defined PY set "PY=%%I"
)
if not defined PY (echo [FAIL] python.exe not found & pause & exit /b 1)

rem ---- tag -> DMA env (shared with consumer; external env wins) ----
call "%~dp0wuchang_tag_env.bat" %TAG%

rem ---- producer transport / codec (same as prod_2077_inst.bat + PBZ) ----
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
rem ---- Wuchang / UE5 SL tag-lane compat (same as PBZ) ----
set "MGPU_SL_TAG_LANE=1"
set "MGPU_FAKE_SL_PLAYER=1"
set "MGPU_STRIP_DLSSG=1"
rem 2026-12-25: strip sl.dlss_g plugin [lock_frame Wuchang profile; Streamline_Hooks:287]:
rem STRIP_DLSSG=1 + SL_LOAD_PLUGIN=0 -> FG inputs via the SL tag lane; fake SetOptions still gates FG.
set "MGPU_SL_LOAD_PLUGIN=0"
set "MGPU_SL_REQUIRE_HUDLESS=0"
set "MGPU_SL_IGNORE_EVAL_TAGS=0"
set "MGPU_SL_HUDLESS_SNAPSHOT=0"
set "MGPU_SL_CP_HUDLESS_UAV=0"
set "MGPU_SL_HUDLESS_AS_COLOUR=1"
rem 2026-12-25: Win+Tab/alt-tab in EXCLUSIVE fullscreen makes UE ResizeBuffers fail (INVALID_CALL);
rem emulate borderless instead (SetFullscreenState swallowed, window made WS_POPUP fullscreen).
if not defined MGPU_FORCE_BORDERLESS set "MGPU_FORCE_BORDERLESS=0"
rem 2026-12-25: Wuchang tests MUST run with in-game HDR OFF (vendor self-HDR + FG crash).
rem Game-side DLSS Frame Generation must be ON; MGPU_GAME_FG_IGNORE=0 keeps eOff authoritative
rem (ignoring eOff kept the producer capturing colour after Win+Tab and held bb refs).
if not defined MGPU_GAME_FG_IGNORE set "MGPU_GAME_FG_IGNORE=0"
rem 2026-12-25: create the game chain OURSELVES borderless (lock_frame OwnSwapchain + OptiScaler shape):
rem drop ALLOW_MODE_SWITCH / Windowed=TRUE / Scaling=STRETCH, hand it back, emulate fullscreen.
if not defined MGPU_BORDERLESS_CHAIN set "MGPU_BORDERLESS_CHAIN=1"
rem 2026-12-25 (lock_frame OwnSwapchain=1 shape): libxess creates the swap chain itself
rem (borderless desc, 1X real frames) and we hand it to the game (vtable hooks).
if not defined MGPU_OWN_CHAIN set "MGPU_OWN_CHAIN=1"
rem ---- V31c: producer phase PLL off unless tag=auto_pll ----
set "LIM_PHASE="
if /I "%TAG%"=="auto_pll" set "LIM_PHASE=1"

set "BK=%RUN%\mgpu_shim_before.ini"
if defined LIM_PHASE (
  "%PY%" -u "%~dp0pbz_shim_ini.py" set "%SHIM_INI%" "MGPU_LIM_PHASE=1" --backup "%BK%"
) else (
  "%PY%" -u "%~dp0pbz_shim_ini.py" del "%SHIM_INI%" MGPU_LIM_PHASE --backup "%BK%"
"%PY%" -u "%~dp0pbz_shim_ini.py" del "%SHIM_INI%" MGPU_DXGI_HOOKS MGPU_SL_ARCH MGPU_XEFG_ACTIVE --backup "%BK%" >nul 2>&1
)
if errorlevel 1 (echo [FAIL] mgpu_shim.ini update ^(phase^) failed & pause & exit /b 1)

"%PY%" -u "%~dp0pbz_shim_ini.py" set "%SHIM_INI%" "MGPU_TRANSPORT=%MGPU_TRANSPORT%" "MGPU_CODEC=%MGPU_CODEC%" "MGPU_FR_CODEC=%MGPU_FR_CODEC%" "MGPU_MV_IMPL=%MGPU_MV_IMPL%" "MGPU_DP_IMPL=%MGPU_DP_IMPL%" "MGPU_UI_PROTO=%MGPU_UI_PROTO%" "MGPU_UI_IMPL=%MGPU_UI_IMPL%" "MGPU_MV_SCALE_PCT=%MGPU_MV_SCALE_PCT%" "MGPU_UI_SPARSE=%MGPU_UI_SPARSE%" "MGPU_DEPTH_FP16=%MGPU_DEPTH_FP16%" "MGPU_MARKER=%MGPU_MARKER%" "MGPU_PACE=%MGPU_PACE%" "MGPU_PACE_HEADROOM=%MGPU_PACE_HEADROOM%" "MGPU_CREDIT=%MGPU_CREDIT%" "MGPU_RECORD_COPY=%MGPU_RECORD_COPY%" "MGPU_COLOUR_POST_PRESENT=%MGPU_COLOUR_POST_PRESENT%" "MGPU_XM_SLOTS=%MGPU_XM_SLOTS%" "MGPU_DEV_D3DCOMPILE=%MGPU_DEV_D3DCOMPILE%" "MGPU_STREAM_FENCE=%MGPU_STREAM_FENCE%" "MGPU_COLOUR_DMA=%MGPU_COLOUR_DMA%" "MGPU_COLOUR_DIRECT=%MGPU_COLOUR_DIRECT%" "MGPU_COLOUR_PACKED=%MGPU_COLOUR_PACKED%" "MGPU_MVDP_DMA=%MGPU_MVDP_DMA%" "MGPU_SL_TAG_LANE=%MGPU_SL_TAG_LANE%" "MGPU_FAKE_SL_PLAYER=%MGPU_FAKE_SL_PLAYER%" "MGPU_STRIP_DLSSG=%MGPU_STRIP_DLSSG%" "MGPU_SL_LOAD_PLUGIN=%MGPU_SL_LOAD_PLUGIN%" "MGPU_SL_REQUIRE_HUDLESS=%MGPU_SL_REQUIRE_HUDLESS%" "MGPU_SL_IGNORE_EVAL_TAGS=%MGPU_SL_IGNORE_EVAL_TAGS%" "MGPU_SL_HUDLESS_SNAPSHOT=%MGPU_SL_HUDLESS_SNAPSHOT%" "MGPU_SL_CP_HUDLESS_UAV=%MGPU_SL_CP_HUDLESS_UAV%" "MGPU_SL_HUDLESS_AS_COLOUR=%MGPU_SL_HUDLESS_AS_COLOUR%" "MGPU_FORCE_BORDERLESS=%MGPU_FORCE_BORDERLESS%" "MGPU_GAME_FG_IGNORE=%MGPU_GAME_FG_IGNORE%" "MGPU_BORDERLESS_CHAIN=%MGPU_BORDERLESS_CHAIN%" "MGPU_OWN_CHAIN=%MGPU_OWN_CHAIN%" "MGPU_FG_BUS=%MGPU_FG_BUS%" "MGPU_LOG_DIR=%RUN%" "MGPU_GPU_PROBE=1" "MGPU_GPU_PROBE_CSV=%RUN%\gpu_busy_wuchang.csv" "MGPU_REFLEX_LOG=%RUN%\reflex_sleep.csv" "MGPU_PCL_TRACE=%RUN%\reflex_markers.csv" "MGPU_LIM_TRACE=%RUN%\lim_trace.csv" "MGPU_PROD_EVENTS=%RUN%\events_producer.csv" "MGPU_PRESENT_TRACE=%RUN%\present_trace.csv" "MGPU_LIM_WAIT_PHASE=reflex"
if errorlevel 1 (echo [FAIL] mgpu_shim.ini update failed & pause & exit /b 1)

rem ---- 2026-12-27：事件总线 P 状态机 tunables（env 覆盖；未设置则删除避免上一轮残留） ----
if defined MGPU_FG_ON_QUIET_MS (
  "%PY%" -u "%~dp0pbz_shim_ini.py" set "%SHIM_INI%" "MGPU_FG_ON_QUIET_MS=%MGPU_FG_ON_QUIET_MS%" --backup "%BK%" >nul
) else (
  "%PY%" -u "%~dp0pbz_shim_ini.py" del "%SHIM_INI%" MGPU_FG_ON_QUIET_MS --backup "%BK%" >nul 2>&1
)
if defined MGPU_FG_EVIDENCE_TIMEOUT_MS (
  "%PY%" -u "%~dp0pbz_shim_ini.py" set "%SHIM_INI%" "MGPU_FG_EVIDENCE_TIMEOUT_MS=%MGPU_FG_EVIDENCE_TIMEOUT_MS%" --backup "%BK%" >nul
) else (
  "%PY%" -u "%~dp0pbz_shim_ini.py" del "%SHIM_INI%" MGPU_FG_EVIDENCE_TIMEOUT_MS --backup "%BK%" >nul 2>&1
)
if defined MGPU_FG_OFF_GRACE_MS (
  "%PY%" -u "%~dp0pbz_shim_ini.py" set "%SHIM_INI%" "MGPU_FG_OFF_GRACE_MS=%MGPU_FG_OFF_GRACE_MS%" --backup "%BK%" >nul
) else (
  "%PY%" -u "%~dp0pbz_shim_ini.py" del "%SHIM_INI%" MGPU_FG_OFF_GRACE_MS --backup "%BK%" >nul 2>&1
)
if defined MGPU_FG_STANDBY_TEARDOWN_MS (
  "%PY%" -u "%~dp0pbz_shim_ini.py" set "%SHIM_INI%" "MGPU_FG_STANDBY_TEARDOWN_MS=%MGPU_FG_STANDBY_TEARDOWN_MS%" --backup "%BK%" >nul
) else (
  "%PY%" -u "%~dp0pbz_shim_ini.py" del "%SHIM_INI%" MGPU_FG_STANDBY_TEARDOWN_MS --backup "%BK%" >nul 2>&1
)

rem ★ 2026-12-27（producer autolaunch）：tag=live 或显式 env 开启时写入 ini（其它回归 tag 清除）
if /I "%TAG%"=="live" if not defined MGPU_FG_SUP_AUTOLAUNCH set "MGPU_FG_SUP_AUTOLAUNCH=1"
if defined MGPU_FG_SUP_AUTOLAUNCH if not defined MGPU_FG_SUP_LAUNCHER set "MGPU_FG_SUP_LAUNCHER=%~dp0cons_wuchang_launch.bat"
if defined MGPU_FG_SUP_AUTOLAUNCH (
  "%PY%" -u "%~dp0pbz_shim_ini.py" set "%SHIM_INI%" "MGPU_FG_SUP_AUTOLAUNCH=%MGPU_FG_SUP_AUTOLAUNCH%" --backup "%BK%" >nul
  "%PY%" -u "%~dp0pbz_shim_ini.py" set "%SHIM_INI%" "MGPU_FG_SUP_LAUNCHER=%MGPU_FG_SUP_LAUNCHER%" --backup "%BK%" >nul
) else (
  "%PY%" -u "%~dp0pbz_shim_ini.py" del "%SHIM_INI%" MGPU_FG_SUP_AUTOLAUNCH --backup "%BK%" >nul 2>&1
  "%PY%" -u "%~dp0pbz_shim_ini.py" del "%SHIM_INI%" MGPU_FG_SUP_LAUNCHER --backup "%BK%" >nul 2>&1
)
> "%RUN%\env_prod_wuchang_inst.txt" echo TAG=%TAG% COLOUR_DMA=%MGPU_COLOUR_DMA% COLOUR_DIRECT=%MGPU_COLOUR_DIRECT% COLOUR_PACKED=%MGPU_COLOUR_PACKED% MVDP_DMA=%MGPU_MVDP_DMA% STREAM_FENCE=%MGPU_STREAM_FENCE% LIM_PHASE=%LIM_PHASE% MARKER=%MGPU_MARKER% HUDLESS_AS_COLOUR=%MGPU_SL_HUDLESS_AS_COLOUR% FG_BUS=%MGPU_FG_BUS% AUTOLAUNCH=%MGPU_FG_SUP_AUTOLAUNCH%
copy /y "%SHIM_INI%" "%RUN%\mgpu_shim_effective.ini" >nul 2>&1

if /I "%PROD_NO_LAUNCH:~0,1%"=="1" (
  echo [OK] mgpu_shim.ini updated; start Wuchang from Steam manually, then return to the run_wuchang_inst window.
  exit /b 0
)
if not exist "%STEAM_EXE%" (echo [FAIL] steam.exe not found: %STEAM_EXE% & pause & exit /b 1)
start "" "%STEAM_EXE%" -applaunch %STEAM_APPID%
echo [OK] Wuchang launch requested via Steam (appid=%STEAM_APPID%); logs to %RUN%
exit /b 0
