@echo off
chcp 65001 >nul
setlocal EnableExtensions
cd /d "%~dp0"
set "TAG=%~1"
if "%TAG%"=="" set "TAG=xactive"
set "GAME=D:\SteamLibrary\steamapps\common\Wuchang Fallen Feathers\Project_Plague\Binaries\Win64"
set "INI=%GAME%\mgpu_shim.ini"
set "PY="
if exist "G:\Python\Python310\python.exe" set "PY=G:\Python\Python310\python.exe"
if not defined PY (for /f "delims=" %%I in ('where python 2^>nul') do if not defined PY set "PY=%%I")
set "PROD_NO_LAUNCH=1"
call "%~dp0prod_wuchang_inst.bat" %TAG%
"%PY%" -u "%~dp0pbz_shim_ini.py" set "%INI%" "MGPU_STRIP_DLSSG=1" "MGPU_SL_LOAD_PLUGIN=0" "MGPU_XEFG_ACTIVE=1"
echo [OK] XeFG ACTIVE (OptiScaler exact, 2x) -- diagnostic for the resize problem
start "" "F:\steam\steam.exe" -applaunch 2277560
pause
exit /b 0
