@echo off
chcp 65001 >nul
setlocal EnableExtensions
cd /d "%~dp0"
rem ============================================================
rem  deploy_pragmata_inst.bat -- deploy producer/host/shaders to PRAGMATA (RE Engine)
rem    RE Engine reads DLLs/ini from E:\PRAGMATA\_storage_ (process-level redirect)
rem    -> every file is deployed to BOTH E:\PRAGMATA\ and E:\PRAGMATA\_storage_\.
rem    build\Release\{xess_mfg_producer.dll, mgpu_vrr_host.exe, fakerFG.dll}
rem    -> bin\ (+ game dirs: dxgi.dll / nvngx_dlssg.dll / fakerFG.dll = fakerFG.dll)
rem    bin\shaders\*.cso -> <dir>\shaders\ ; fr_codec.hlsl + fr_codec.cfg=1
rem  (close PRAGMATA first; backup in logs\instpragmata_deploy_backup)
rem ============================================================
set "GAME=E:\PRAGMATA"
set "STORAGE=%GAME%\_storage_"
set "BK=%~dp0logs\instpragmata_deploy_backup"
if not exist "%~dp0logs" mkdir "%~dp0logs"
if not exist "%BK%" mkdir "%BK%"
if not exist "%BK%\shaders_root" mkdir "%BK%\shaders_root"
if not exist "%BK%\shaders_storage" mkdir "%BK%\shaders_storage"
if not exist "%BK%\old_root" mkdir "%BK%\old_root"
if not exist "%BK%\old_storage" mkdir "%BK%\old_storage"
if not exist "%GAME%\PRAGMATA.exe" (echo [FAIL] PRAGMATA game dir not found: %GAME% & pause & exit /b 1)
if not exist "%STORAGE%" (echo [FAIL] PRAGMATA _storage_ dir not found: %STORAGE% & pause & exit /b 1)

if not exist "%~dp0build\Release\xess_mfg_producer.dll" (echo [FAIL] build\Release\xess_mfg_producer.dll missing & pause & exit /b 1)
if not exist "%~dp0build\Release\mgpu_vrr_host.exe" (echo [FAIL] build\Release\mgpu_vrr_host.exe missing & pause & exit /b 1)
if not exist "%~dp0build\Release\fakerFG.dll" (echo [FAIL] build\Release\fakerFG.dll missing & pause & exit /b 1)

echo [deploy] producer DLL to bin + PRAGMATA root + _storage_
if exist "%GAME%\xess_mfg_producer.dll" if not exist "%BK%\root_xess_mfg_producer.dll" copy /y "%GAME%\xess_mfg_producer.dll" "%BK%\root_xess_mfg_producer.dll" >nul
if exist "%STORAGE%\xess_mfg_producer.dll" if not exist "%BK%\storage_xess_mfg_producer.dll" copy /y "%STORAGE%\xess_mfg_producer.dll" "%BK%\storage_xess_mfg_producer.dll" >nul
copy /y "%~dp0build\Release\xess_mfg_producer.dll" "%~dp0bin\" >nul || goto fail_locked
copy /y "%~dp0build\Release\xess_mfg_producer.dll" "%GAME%\" >nul || goto fail_locked
copy /y "%~dp0build\Release\xess_mfg_producer.dll" "%STORAGE%\" >nul || goto fail_locked

echo [deploy] vrr_host to bin
if exist "%~dp0bin\mgpu_vrr_host.exe" if not exist "%BK%\mgpu_vrr_host.exe" copy /y "%~dp0bin\mgpu_vrr_host.exe" "%BK%\" >nul
copy /y "%~dp0build\Release\mgpu_vrr_host.exe" "%~dp0bin\" >nul || goto fail_locked

echo [deploy] fakerFG.dll to root + _storage_ (dxgi / nvngx_dlssg / fakerFG)
for %%n in (dxgi.dll nvngx_dlssg.dll fakerFG.dll) do (
  if exist "%GAME%\%%n" if not exist "%BK%\root_%%n" copy /y "%GAME%\%%n" "%BK%\root_%%n" >nul 2>&1
  if exist "%STORAGE%\%%n" if not exist "%BK%\storage_%%n" copy /y "%STORAGE%\%%n" "%BK%\storage_%%n" >nul 2>&1
  copy /y "%~dp0build\Release\fakerFG.dll" "%GAME%\%%n" >nul 2>&1 || goto fail_locked
  copy /y "%~dp0build\Release\fakerFG.dll" "%STORAGE%\%%n" >nul 2>&1 || goto fail_locked
)

echo [deploy] shaders (bin\shaders\*.cso to root\shaders + _storage_\shaders)
if not exist "%GAME%\shaders" mkdir "%GAME%\shaders"
if not exist "%STORAGE%\shaders" mkdir "%STORAGE%\shaders"
for %%f in ("%~dp0bin\shaders\*.cso") do (
  if not exist "%BK%\shaders_root\%%~nxf" copy /y "%%~ff" "%BK%\shaders_root\" >nul 2>&1
  if not exist "%BK%\shaders_storage\%%~nxf" copy /y "%%~ff" "%BK%\shaders_storage\" >nul 2>&1
  copy /y "%%~ff" "%GAME%\shaders\" >nul 2>&1 || goto fail_locked
  copy /y "%%~ff" "%STORAGE%\shaders\" >nul 2>&1 || goto fail_locked
)

echo [deploy] fr_codec.hlsl + fr_codec.cfg=1 (both dirs)
set "HLSL="
for %%h in ("%~dp0bench\fr_codec.hlsl" "%~dp0src\tools\perf\win\fr_codec.hlsl" "%~dp0fr_codec.hlsl") do (
  if not defined HLSL if exist "%%~h" set "HLSL=%%~h"
)
if not defined HLSL (echo [FAIL] fr_codec.hlsl source not found ^(bench\fr_codec.hlsl^) & pause & exit /b 1)
if exist "%GAME%\fr_codec.hlsl" if not exist "%BK%\root_fr_codec.hlsl" copy /y "%GAME%\fr_codec.hlsl" "%BK%\root_fr_codec.hlsl" >nul 2>&1
if exist "%STORAGE%\fr_codec.hlsl" if not exist "%BK%\storage_fr_codec.hlsl" copy /y "%STORAGE%\fr_codec.hlsl" "%BK%\storage_fr_codec.hlsl" >nul 2>&1
if exist "%GAME%\fr_codec.cfg" if not exist "%BK%\root_fr_codec.cfg" copy /y "%GAME%\fr_codec.cfg" "%BK%\root_fr_codec.cfg" >nul 2>&1
if exist "%STORAGE%\fr_codec.cfg" if not exist "%BK%\storage_fr_codec.cfg" copy /y "%STORAGE%\fr_codec.cfg" "%BK%\storage_fr_codec.cfg" >nul 2>&1
copy /y "%HLSL%" "%GAME%\fr_codec.hlsl" >nul || goto fail_locked
copy /y "%HLSL%" "%STORAGE%\fr_codec.hlsl" >nul || goto fail_locked
> "%GAME%\fr_codec.cfg" echo 1
> "%STORAGE%\fr_codec.cfg" echo 1

echo [deploy] move old lock_frame-era files out of game dirs (backup\old_*)
for %%f in (fakerFG.ini game_capture.addon64 game_capture.ini game_capture.log PRAGMATA_fakerFG.log CrashReport_fakerFG.log) do (
  if exist "%GAME%\%%f" if not exist "%BK%\old_root\%%f" move /y "%GAME%\%%f" "%BK%\old_root\" >nul 2>&1
)
for %%f in (fakerFG.ini game_capture.addon64 game_capture.ini game_capture.log PRAGMATA_fakerFG.log CrashReport_fakerFG.log) do (
  if exist "%STORAGE%\%%f" if not exist "%BK%\old_storage\%%f" move /y "%STORAGE%\%%f" "%BK%\old_storage\" >nul 2>&1
)

echo [deploy] done.
echo [deploy] PRAGMATA ini is written per-run by prod_pragmata_live.bat (root + _storage_).
echo [deploy] next: run start_pragmata_live.bat, then start PRAGMATA.exe.
pause
exit /b 0

:fail_locked
echo [FAIL] copy failed - close PRAGMATA first, then run this bat again.
pause
exit /b 1
