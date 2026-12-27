@echo off
chcp 65001 >nul
setlocal EnableExtensions
set "GAME=D:\SteamLibrary\steamapps\common\Wuchang Fallen Feathers\Project_Plague\Binaries\Win64"
for %%n in (nvngx_dlssg.dll) do if exist "%GAME%\%%n.mgpu" move /y "%GAME%\%%n.mgpu" "%GAME%\%%n" >nul
for %%n in (dxgi.dll fakerFG.dll nvngx_dlssg.dll xess_mfg_producer.dll) do if exist "%GAME%\%%n.off" move /y "%GAME%\%%n.off" "%GAME%\%%n" >nul
echo [OK] restored Wuchang DLL names (*.mgpu / *.off -> original).
pause
exit /b 0
