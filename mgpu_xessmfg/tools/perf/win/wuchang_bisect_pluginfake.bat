@echo off
chcp 65001 >nul
setlocal EnableExtensions
cd /d "%~dp0"
set "GAME=D:\SteamLibrary\steamapps\common\Wuchang Fallen Feathers\Project_Plague\Binaries\Win64"
set "INI=%GAME%\mgpu_shim.ini"
set "PY="
if exist "G:\Python\Python310\python.exe" set "PY=G:\Python\Python310\python.exe"
if not defined PY (for /f "delims=" %%I in ('where python 2^>nul') do if not defined PY set "PY=%%I")
if not defined PY (echo [FAIL] python not found & pause & exit /b 1)
tasklist /FI "IMAGENAME eq Project_Plague-Win64-Shipping.exe" 2>nul | find /I "Project_Plague-Win64-Shipping.exe" >nul
if not errorlevel 1 (echo [WARN] close Wuchang first & pause & exit /b 1)
if exist "%GAME%\nvngx_dlssg.dll.mgpu" move /y "%GAME%\nvngx_dlssg.dll.mgpu" "%GAME%\nvngx_dlssg.dll" >nul
set "PROD_NO_LAUNCH=1"
call "%~dp0prod_wuchang_inst.bat" %~1
"%PY%" -u "%~dp0pbz_shim_ini.py" del "%INI%" MGPU_REFLEX_LOG MGPU_PCL_TRACE MGPU_LIM_TRACE MGPU_PROD_EVENTS MGPU_PRESENT_TRACE MGPU_LIM_WAIT_PHASE
"%PY%" -u "%~dp0pbz_shim_ini.py" set "%INI%" "MGPU_DXGI_HOOKS=0" "MGPU_GPU_PROBE=0" "MGPU_STRIP_DLSSG=0" "MGPU_FAKE_SL_PLAYER=1" "MGPU_SL_LOAD_PLUGIN=1"
if errorlevel 1 (echo [FAIL] ini update failed & pause & exit /b 1)
rem hide our nvngx_dlssg.dll so the real sl.dlss_g plugin uses the driver NGX runtime
if exist "%GAME%\nvngx_dlssg.dll" move /y "%GAME%\nvngx_dlssg.dll" "%GAME%\nvngx_dlssg.dll.mgpu" >nul
echo [OK] BISECT-PLUGINFAKE: plugin loaded (strip=0, SL_LOAD_PLUGIN=1, fake SetOptions still on),
     nvngx_dlssg.dll renamed to .mgpu, dxgi hooks OFF, no gpuprobe/reflex/trace.
echo     DLSS Frame Generation in menu can be OFF or ON (SetOptions is still our fake).
start "" "F:\steam\steam.exe" -applaunch 2277560
pause
exit /b 0
