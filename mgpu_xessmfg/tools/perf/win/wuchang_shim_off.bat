@echo off
chcp 65001 >nul
setlocal EnableExtensions
rem Disable the mgpu shim in Wuchang (rename our DLLs to *.off) for a VANILLA A/B test.
rem Use: close game -> run this -> start Wuchang from Steam -> test (e.g. Win+Tab) ->
rem      run wuchang_shim_on.bat to restore.
set "G=D:\SteamLibrary\steamapps\common\Wuchang Fallen Feathers\Project_Plague\Binaries\Win64"
if not exist "%G%" (echo [FAIL] game dir not found: %G% & pause & exit /b 1)
for %%n in (dxgi.dll fakerFG.dll nvngx_dlssg.dll xess_mfg_producer.dll) do (
  if exist "%G%\%%n" if not exist "%G%\%%n.off" move /y "%G%\%%n" "%G%\%%n.off" >nul
)
for %%n in (dxgi.dll fakerFG.dll nvngx_dlssg.dll xess_mfg_producer.dll) do (
  if exist "%G%\%%n.off" (echo [off] %%n) else (echo [warn] %%n.off missing - perhaps already off?)
)
echo [OK] shim disabled. Launch Wuchang from Steam now. Restore later with wuchang_shim_on.bat
pause
exit /b 0
