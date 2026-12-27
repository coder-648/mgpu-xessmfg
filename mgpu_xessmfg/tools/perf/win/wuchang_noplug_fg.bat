@echo off
chcp 65001 >nul
setlocal EnableExtensions
cd /d "%~dp0"
rem ============================================================
rem  wuchang_noplug_fg.bat [tag]
rem  Same as the full Wuchang config (own chain / 1X XeFG feed) but with the real
rem  sl.dlss_g plugin stripped (STRIP_DLSSG=1, SL_LOAD_PLUGIN=0) -- lock_frame's
rem  Wuchang profile. Checks whether the loaded-but-not-activated plugin was the
rem  one holding the backbuffer ref at Win+Tab.
rem ============================================================
set "TAG=%~1"
if "%TAG%"=="" set "TAG=noplug"
set "GAME=D:\SteamLibrary\steamapps\common\Wuchang Fallen Feathers\Project_Plague\Binaries\Win64"
set "INI=%GAME%\mgpu_shim.ini"
set "PY="
if exist "G:\Python\Python310\python.exe" set "PY=G:\Python\Python310\python.exe"
if not defined PY (for /f "delims=" %%I in ('where python 2^>nul') do if not defined PY set "PY=%%I")
if not defined PY (echo [FAIL] python not found & pause & exit /b 1)
set "PROD_NO_LAUNCH=1"
call "%~dp0prod_wuchang_inst.bat" %TAG%
"%PY%" -u "%~dp0pbz_shim_ini.py" set "%INI%" "MGPU_STRIP_DLSSG=1" "MGPU_SL_LOAD_PLUGIN=0"
if errorlevel 1 (echo [FAIL] ini update failed & pause & exit /b 1)
echo [OK] full config + STRIP_DLSSG=1 / SL_LOAD_PLUGIN=0 (lock_frame Wuchang profile)
echo     1) enter gameplay, DLSS SR ON + DLSS Frame Generation ON
start "" "F:\steam\steam.exe" -applaunch 2277560
pause
exit /b 0
