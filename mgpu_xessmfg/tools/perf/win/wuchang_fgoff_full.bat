@echo off
chcp 65001 >nul
setlocal EnableExtensions
cd /d "%~dp0"
rem ============================================================
rem  wuchang_fgoff_full.bat [tag] [secs]
rem  Full shim config for Wuchang but: game's DLSS Frame Generation stays OFF
rem  (safe for Win+Tab) and our gate treats it as ON via MGPU_GAME_FG_IGNORE=1.
rem  We check whether the SL tag lane still gets inputs in that state.
rem ============================================================
set "TAG=%~1"
if "%TAG%"=="" set "TAG=fgoff"
set "GAME=D:\SteamLibrary\steamapps\common\Wuchang Fallen Feathers\Project_Plague\Binaries\Win64"
set "INI=%GAME%\mgpu_shim.ini"
set "PY="
if exist "G:\Python\Python310\python.exe" set "PY=G:\Python\Python310\python.exe"
if not defined PY (for /f "delims=" %%I in ('where python 2^>nul') do if not defined PY set "PY=%%I")
if not defined PY (echo [FAIL] python not found & pause & exit /b 1)
tasklist /FI "IMAGENAME eq Project_Plague-Win64-Shipping.exe" 2>nul | find /I "Project_Plague-Win64-Shipping.exe" >nul
if not errorlevel 1 (echo [WARN] close Wuchang first & pause & exit /b 1)
if exist "%GAME%\nvngx_dlssg.dll" (echo [WARN] nvngx_dlssg.dll present - delete it first ^(deploy_wuchang_inst.bat removes it^) & pause & exit /b 1)
set "PROD_NO_LAUNCH=1"
call "%~dp0prod_wuchang_inst.bat" %TAG%
"%PY%" -u "%~dp0pbz_shim_ini.py" set "%INI%" "MGPU_GAME_FG_IGNORE=1" "MGPU_SL_LOAD_PLUGIN=1" "MGPU_STRIP_DLSSG=0" "MGPU_FAKE_SL_PLAYER=1" "MGPU_FORCE_BORDERLESS=0"
if errorlevel 1 (echo [FAIL] ini update failed & pause & exit /b 1)
echo [OK] full shim + MGPU_GAME_FG_IGNORE=1 (game FG must stay OFF in menu).
echo     Logs: logs\instwuchang_%TAG%      fakerFG.log = %GAME%\fakerFG.log
start "" "F:\steam\steam.exe" -applaunch 2277560
echo.
echo  1) enter gameplay, keep DLSS Frame Generation OFF (DLSS Super Resolution ON)
echo  2) stay ~30s (no Win+Tab yet)
echo  3) open console window of run script later if you also want the consumer
pause
exit /b 0
