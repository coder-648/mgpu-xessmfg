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
call "%~dp0prod_wuchang_inst.bat" nolane
"%PY%" -u "%~dp0pbz_shim_ini.py" set "%INI%" "MGPU_SL_TAG_LANE=0"
if errorlevel 1 (echo [FAIL] ini update failed & pause & exit /b 1)
echo [OK] full config + MGPU_SL_TAG_LANE=0 (no SL-lane GPU work / no publish; FG on in game).
echo     This isolates whether our tag-lane GPU work is what holds the backbuffer ref.
start "" "F:\steam\steam.exe" -applaunch 2277560
pause
exit /b 0
