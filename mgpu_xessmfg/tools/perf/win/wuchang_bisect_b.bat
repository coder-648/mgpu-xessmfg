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
set "PROD_NO_LAUNCH=1"
call "%~dp0prod_wuchang_inst.bat" nob
"%PY%" -u "%~dp0pbz_shim_ini.py" set "%INI%" "MGPU_SL_TAG_LANE=0" "MGPU_STRIP_DLSSG=1" "MGPU_SL_LOAD_PLUGIN=0"
if errorlevel 1 (echo [FAIL] ini update failed & pause & exit /b 1)
echo [OK] BISECT-B: tag lane OFF + DLSS-G plugin NOT loaded (strip=1, load_plugin=0), fake player ON, full dxgi hooks.
echo     FG on in game -^> Win+Tab. Tests whether the loaded sl.dlss_g plugin holds the extra ref.
start "" "F:\steam\steam.exe" -applaunch 2277560
pause
exit /b 0
