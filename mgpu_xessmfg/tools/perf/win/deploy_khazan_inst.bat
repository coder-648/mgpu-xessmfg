@echo off
chcp 65001 >nul
setlocal EnableExtensions
cd /d "%~dp0"
rem ============================================================
rem  deploy_khazan_inst.bat -- deploy producer/host/shaders to Khazan (UE 4.27)
rem    build\Release\{xess_mfg_producer.dll, mgpu_vrr_host.exe, fakerFG.dll}
rem    -> bin\ (+ Khazan game dir: dxgi.dll / nvngx_dlssg.dll / fakerFG.dll
rem       are all the same fakerFG.dll)
rem    bin\shaders\*.cso -> <Khazan>\shaders\
rem    fr_codec.hlsl -> <Khazan>\fr_codec.hlsl ; fr_codec.cfg = 1
rem  Khazan exe dir: F:\The First Berserker Khazan\BBQ\Binaries\Win64
rem  (close Khazan first; backup in logs\instkhazan_deploy_backup)
rem  Also moves the older lock_frame-era files (fakerFG.ini, lock_frame\, ...)
rem  out of the exe dir into the backup (they are not used by the new baseline).
rem ============================================================
set "GAME=F:\The First Berserker Khazan\BBQ\Binaries\Win64"
set "BK=%~dp0logs\instkhazan_deploy_backup"
if not exist "%~dp0logs" mkdir "%~dp0logs"
if not exist "%BK%" mkdir "%BK%"
if not exist "%BK%\shaders" mkdir "%BK%\shaders"
if not exist "%BK%\old" mkdir "%BK%\old"
if not exist "%GAME%\BBQ-Win64-Shipping.exe" (echo [FAIL] Khazan game dir not found: %GAME% & pause & exit /b 1)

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

echo [deploy] backup + copy producer DLL to bin and Khazan dir
if exist "%~dp0bin\xess_mfg_producer.dll" if not exist "%BK%\xess_mfg_producer.dll" copy /y "%~dp0bin\xess_mfg_producer.dll" "%BK%\" >nul
if exist "%GAME%\xess_mfg_producer.dll" if not exist "%BK%\game_xess_mfg_producer.dll" copy /y "%GAME%\xess_mfg_producer.dll" "%BK%\" >nul
copy /y "%~dp0build\Release\xess_mfg_producer.dll" "%~dp0bin\" >nul || goto fail_locked
copy /y "%~dp0build\Release\xess_mfg_producer.dll" "%GAME%\" >nul || goto fail_locked

echo [deploy] copy vrr_host to bin
if exist "%~dp0bin\mgpu_vrr_host.exe" if not exist "%BK%\mgpu_vrr_host.exe" copy /y "%~dp0bin\mgpu_vrr_host.exe" "%BK%\" >nul
copy /y "%~dp0build\Release\mgpu_vrr_host.exe" "%~dp0bin\" >nul || goto fail_locked

echo [deploy] copy fakerFG.dll to Khazan dxgi/nvngx_dlssg/fakerFG
for %%n in (dxgi.dll nvngx_dlssg.dll fakerFG.dll) do (
  if exist "%GAME%\%%n" if not exist "%BK%\game_%%n" copy /y "%GAME%\%%n" "%BK%\game_%%n" >nul 2>&1
  copy /y "%~dp0build\Release\fakerFG.dll" "%GAME%\%%n" >nul 2>&1 || goto fail_locked
)

echo [deploy] copy shaders (bin\shaders\*.cso to Khazan\shaders)
if not exist "%GAME%\shaders" mkdir "%GAME%\shaders"
for %%f in ("%~dp0bin\shaders\*.cso") do (
  if not exist "%BK%\shaders\%%~nxf" copy /y "%%~ff" "%BK%\shaders\" >nul 2>&1
  copy /y "%%~ff" "%GAME%\shaders\" >nul 2>&1 || goto fail_locked
)

echo [deploy] copy fr_codec.hlsl + fr_codec.cfg=1 (MV+DP FR enabled)
set "HLSL="
for %%h in ("%~dp0bench\fr_codec.hlsl" "%~dp0src\tools\perf\win\fr_codec.hlsl" "%~dp0fr_codec.hlsl") do (
  if not defined HLSL if exist "%%~h" set "HLSL=%%~h"
)
if not defined HLSL (
  echo [FAIL] fr_codec.hlsl source not found ^(bench\fr_codec.hlsl^)
  pause & exit /b 1
)
if exist "%GAME%\fr_codec.hlsl" if not exist "%BK%\fr_codec.hlsl" copy /y "%GAME%\fr_codec.hlsl" "%BK%\" >nul 2>&1
if exist "%GAME%\fr_codec.cfg" if not exist "%BK%\fr_codec.cfg" copy /y "%GAME%\fr_codec.cfg" "%BK%\" >nul 2>&1
copy /y "%HLSL%" "%GAME%\fr_codec.hlsl" >nul || goto fail_locked
> "%GAME%\fr_codec.cfg" echo 1

echo [deploy] move older lock_frame-era files out of Khazan dir (backup\old)
for %%f in (fakerFG.ini fakerFG.ini.bak_56508703 fakerFG.ini.default150 game_capture.addon64 game_capture.ini collect_logs.bat BBQ-Win64-Shipping_fakerFG.log BBQ-Win64-Shipping_mfg_producer.log) do (
  if exist "%GAME%\%%f" if not exist "%BK%\old\%%f" move /y "%GAME%\%%f" "%BK%\old\" >nul 2>&1
)
if exist "%GAME%\lock_frame" if not exist "%BK%\old\lock_frame" move /y "%GAME%\lock_frame" "%BK%\old\" >nul 2>&1

echo [deploy] done.
echo [deploy] Khazan ini is written per-run by prod_khazan_live.bat.
echo [deploy] next: run start_khazan_live.bat, then start Khazan.
pause
exit /b 0

:fail_locked
echo [FAIL] copy failed - close Khazan first, then run this bat again.
pause
exit /b 1
