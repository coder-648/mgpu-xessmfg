@echo off
chcp 65001 >nul
setlocal EnableExtensions
cd /d "%~dp0"
rem ============================================================
rem  deploy_wuchang_inst.bat -- deploy producer/host/shaders to Wuchang (UE5)
rem    build\Release\{xess_mfg_producer.dll, mgpu_vrr_host.exe, fakerFG.dll}
rem    -> bin\ (+ Wuchang game dir: dxgi.dll / nvngx_dlssg.dll / fakerFG.dll
rem       are all the same fakerFG.dll)
rem    bin\shaders\*.cso -> <Wuchang>\shaders\
rem    fr_codec.cfg = 1 ; fr_codec.hlsl (next to the exe -- required by fr_ready; missing it disables codec)
rem  Wuchang game dir: D:\SteamLibrary\steamapps\common\Wuchang Fallen Feathers\Project_Plague\Binaries\Win64
rem  (close Wuchang first; backup in logs\instwuchang_deploy_backup)
rem ============================================================
set "GAME=D:\SteamLibrary\steamapps\common\Wuchang Fallen Feathers\Project_Plague\Binaries\Win64"
set "BK=%~dp0logs\instwuchang_deploy_backup"
if not exist "%~dp0logs" mkdir "%~dp0logs"
if not exist "%BK%" mkdir "%BK%"
if not exist "%BK%\shaders" mkdir "%BK%\shaders"
if not exist "%GAME%\Project_Plague-Win64-Shipping.exe" (echo [FAIL] Wuchang game dir not found: %GAME% & pause & exit /b 1)

if not exist "%~dp0build\Release\xess_mfg_producer.dll" (
  echo [FAIL] build\Release\xess_mfg_producer.dll missing
  pause & exit /b 1
)
if not exist "%~dp0build\Release\mgpu_vrr_host.exe" (
  echo [FAIL] build\Release\mgpu_vrr_host.exe missing
  pause & exit /b 1
)
if not exist "%~dp0build\Release\fakerFG.dll" (
  echo [FAIL] build\Release\fakerFG.dll missing
  pause & exit /b 1
)

echo [deploy] backup + copy producer DLL to bin and Wuchang dir
if exist "%~dp0bin\xess_mfg_producer.dll" if not exist "%BK%\xess_mfg_producer.dll" copy /y "%~dp0bin\xess_mfg_producer.dll" "%BK%\" >nul
if exist "%GAME%\xess_mfg_producer.dll" if not exist "%BK%\game_xess_mfg_producer.dll" copy /y "%GAME%\xess_mfg_producer.dll" "%BK%\" >nul
copy /y "%~dp0build\Release\xess_mfg_producer.dll" "%~dp0bin\" >nul || goto fail_locked
copy /y "%~dp0build\Release\xess_mfg_producer.dll" "%GAME%\" >nul || goto fail_locked

echo [deploy] copy vrr_host to bin
if exist "%~dp0bin\mgpu_vrr_host.exe" if not exist "%BK%\mgpu_vrr_host.exe" copy /y "%~dp0bin\mgpu_vrr_host.exe" "%BK%\" >nul
copy /y "%~dp0build\Release\mgpu_vrr_host.exe" "%~dp0bin\" >nul || goto fail_locked

echo [deploy] copy fakerFG.dll to Wuchang dxgi/nvngx_dlssg/fakerFG
rem 2026-12-25: do NOT deploy our DLL as nvngx_dlssg.dll on Wuchang -- with the real sl.dlss_g plugin
rem loaded it would be picked up as the NGX DLSS-G runtime (boot AV). Remove any existing one.
if exist "%GAME%\nvngx_dlssg.dll" (
  if not exist "%BK%\game_nvngx_dlssg.dll" copy /y "%GAME%\nvngx_dlssg.dll" "%BK%\game_nvngx_dlssg.dll" >nul 2>&1
  del /q "%GAME%\nvngx_dlssg.dll" >nul 2>&1
)
for %%n in (dxgi.dll fakerFG.dll) do (
  if exist "%GAME%\%%n" if not exist "%BK%\game_%%n" copy /y "%GAME%\%%n" "%BK%\game_%%n" >nul 2>&1
  copy /y "%~dp0build\Release\fakerFG.dll" "%GAME%\%%n" >nul 2>&1 || goto fail_locked
)

echo [deploy] copy shaders (bin\shaders\*.cso to Wuchang\shaders)
if not exist "%GAME%\shaders" mkdir "%GAME%\shaders"
for %%f in ("%~dp0bin\shaders\*.cso") do (
  if not exist "%BK%\shaders\%%~nxf" copy /y "%%~ff" "%BK%\shaders\" >nul 2>&1
  copy /y "%%~ff" "%GAME%\shaders\" >nul 2>&1 || goto fail_locked
)

echo [deploy] copy fr_codec.hlsl next to the exe (fr_ready requires it)
if not exist "%~dp0bench\fr_codec.hlsl" (echo [FAIL] bench\fr_codec.hlsl missing & pause & exit /b 1)
if exist "%GAME%\fr_codec.hlsl" if not exist "%BK%\fr_codec.hlsl" copy /y "%GAME%\fr_codec.hlsl" "%BK%\" >nul
copy /y "%~dp0bench\fr_codec.hlsl" "%GAME%\fr_codec.hlsl" >nul || goto fail_locked

echo [deploy] set fr_codec.cfg=1 (MV+DP FR enabled)
if exist "%GAME%\fr_codec.cfg" if not exist "%BK%\fr_codec.cfg" copy /y "%GAME%\fr_codec.cfg" "%BK%\" >nul
> "%GAME%\fr_codec.cfg" echo 1

echo [deploy] done.
echo [deploy] Wuchang ini is written per-run by prod_wuchang_inst.bat (Steam launch).
echo [deploy] next: double-click run_wuchang_mvdppdma.bat  (default: auto 120)
pause
exit /b 0

:fail_locked
echo [FAIL] copy failed - close Wuchang first, then run this bat again.
pause
exit /b 1
