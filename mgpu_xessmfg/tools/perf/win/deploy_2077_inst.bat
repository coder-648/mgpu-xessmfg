@echo off
chcp 65001 >nul
setlocal EnableExtensions
cd /d "%~dp0"
set "GAME=E:\SteamLibrary\steamapps\common\Cyberpunk 2077\bin\x64"
set "BK=%~dp0logs\inst2077_deploy_backup"
if not exist "%~dp0logs" mkdir "%~dp0logs"
if not exist "%BK%" mkdir "%BK%"
if not exist "%BK%\shaders" mkdir "%BK%\shaders"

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

echo [deploy] backup + copy producer DLL to bin and game dir
if exist "%~dp0bin\xess_mfg_producer.dll" if not exist "%BK%\xess_mfg_producer.dll" copy /y "%~dp0bin\xess_mfg_producer.dll" "%BK%\" >nul
if exist "%GAME%\xess_mfg_producer.dll" if not exist "%BK%\game_xess_mfg_producer.dll" copy /y "%GAME%\xess_mfg_producer.dll" "%BK%\game_xess_mfg_producer.dll" >nul
copy /y "%~dp0build\Release\xess_mfg_producer.dll" "%~dp0bin\" >nul
copy /y "%~dp0build\Release\xess_mfg_producer.dll" "%GAME%\" >nul

echo [deploy] copy fakerFG.dll to CP2077 dxgi/nvngx_dlssg/fakerFG (backup first)
for %%n in (dxgi.dll nvngx_dlssg.dll fakerFG.dll) do (
  if exist "%GAME%\%%n" if not exist "%BK%\game_%%n" copy /y "%GAME%\%%n" "%BK%\game_%%n" >nul 2>&1
  copy /y "%~dp0build\Release\fakerFG.dll" "%GAME%\%%n" >nul 2>&1 || (echo [FAIL] copy fakerFG.dll to %%n failed & pause & exit /b 1)
)

echo [deploy] copy vrr_host to bin
if exist "%~dp0bin\mgpu_vrr_host.exe" if not exist "%BK%\mgpu_vrr_host.exe" copy /y "%~dp0bin\mgpu_vrr_host.exe" "%BK%\" >nul
copy /y "%~dp0build\Release\mgpu_vrr_host.exe" "%~dp0bin\" >nul

echo [deploy] copy fr_*.cso to game shaders (backup in %BK%\shaders)
for %%f in ("%~dp0bin\shaders\*.cso") do (
  if not exist "%BK%\shaders\%%~nxf" copy /y "%%~ff" "%BK%\shaders\" >nul
  copy /y "%%~ff" "%GAME%\shaders\" >nul
)

echo [deploy] copy fr_codec.hlsl next to the exe (fr_ready requires it)
if not exist "%~dp0bench\fr_codec.hlsl" (echo [FAIL] bench\fr_codec.hlsl missing & pause & exit /b 1)
if exist "%GAME%\fr_codec.hlsl" if not exist "%BK%\fr_codec.hlsl" copy /y "%GAME%\fr_codec.hlsl" "%BK%\" >nul
copy /y "%~dp0bench\fr_codec.hlsl" "%GAME%\fr_codec.hlsl" >nul

echo [deploy] set fr_codec.cfg=1 (MV+DP FR enabled)
if exist "%GAME%\fr_codec.cfg" if not exist "%BK%\fr_codec.cfg" copy /y "%GAME%\fr_codec.cfg" "%BK%\" >nul
> "%GAME%\fr_codec.cfg" echo 1

echo [deploy] done. Next: run_2077_inst.bat fr
pause
exit /b 0
