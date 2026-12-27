@echo off
chcp 65001 >nul
setlocal EnableExtensions
rem Restore the mgpu shim in Wuchang (rename *.off back).
set "G=D:\SteamLibrary\steamapps\common\Wuchang Fallen Feathers\Project_Plague\Binaries\Win64"
if not exist "%G%" (echo [FAIL] game dir not found: %G% & pause & exit /b 1)
for %%n in (dxgi.dll fakerFG.dll nvngx_dlssg.dll xess_mfg_producer.dll) do (
  if exist "%G%\%%n.off" move /y "%G%\%%n.off" "%G%\%%n" >nul
)
for %%n in (dxgi.dll fakerFG.dll nvngx_dlssg.dll xess_mfg_producer.dll) do (
  if exist "%G%\%%n" (echo [on] %%n) else (echo [warn] %%n missing)
)
echo [OK] shim restored.
pause
exit /b 0
