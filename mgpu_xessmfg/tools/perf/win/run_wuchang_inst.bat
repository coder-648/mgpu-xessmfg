@echo off
chcp 65001 >nul
setlocal EnableExtensions
cd /d "%~dp0"

rem ============================================================
rem  run_wuchang_inst.bat [tag] [seconds]
rem    Wuchang (UE5, Steam appid 2277560) real-machine test, mirrors run_2077_inst.bat
rem    flow: preflight -> write Wuchang mgpu_shim.ini + launch via Steam ->
rem          user loads save / enables DLSS SR+FG -> consumer runs N seconds
rem          -> summary.txt
rem  NOTE: Wuchang must be launched by Steam; env vars set in this bat only
rem        reach the consumer (mgpu_vrr_host.exe). Producer/shim config
rem        goes to D:\SteamLibrary\steamapps\common\Wuchang Fallen Feathers\Project_Plague\Binaries\Win64\mgpu_shim.ini
rem        (written by prod_wuchang_inst.bat).
rem ============================================================

set "TAG=%~1"
if "%TAG%"=="" set "TAG=auto"
set "SECS=%~2"
if "%SECS%"=="" set "SECS=120"

if /I not "%TAG%"=="fr" if /I not "%TAG%"=="m3" if /I not "%TAG%"=="m3_long" if /I not "%TAG%"=="k3" if /I not "%TAG%"=="k2" if /I not "%TAG%"=="auto" if /I not "%TAG%"=="bus" if /I not "%TAG%"=="auto_ll" if /I not "%TAG%"=="auto_ll1" if /I not "%TAG%"=="auto_nd" if /I not "%TAG%"=="auto_cd" if /I not "%TAG%"=="auto_cdma" if /I not "%TAG%"=="auto_notrim" if /I not "%TAG%"=="auto_pll" if /I not "%TAG%"=="auto_tear" (
  echo usage: run_wuchang_inst.bat [auto^|bus^|k2^|k3^|fr^|m3^|auto_ll^|auto_ll1^|auto_nd^|auto_cd^|auto_cdma^|auto_notrim^|auto_pll^|auto_tear] [seconds]
  pause
  exit /b 2
)

set "GAME=D:\SteamLibrary\steamapps\common\Wuchang Fallen Feathers\Project_Plague\Binaries\Win64"

set "PY="
if exist "G:\Python\Python310\python.exe" set "PY=G:\Python\Python310\python.exe"
if not defined PY (
  for /f "delims=" %%I in ('where python 2^>nul') do if not defined PY set "PY=%%I"
)
if not defined PY (
  echo [FAIL] python.exe not found ^(set PY in this bat^)
  pause
  exit /b 1
)

tasklist /FI "IMAGENAME eq Project_Plague-Win64-Shipping.exe" 2>nul | find /I "Project_Plague-Win64-Shipping.exe" >nul
if not errorlevel 1 (
  echo [WARN] Project_Plague-Win64-Shipping.exe is already running.
  echo        Close the game first, then run this script again for a clean run.
  pause
  exit /b 1
)

set "RUN=%~dp0logs\instwuchang_%TAG%"
if not exist "%RUN%" goto have_run
for /f %%i in ('powershell -NoProfile -Command "Get-Date -Format yyyyMMdd_HHmmss"') do set "TS=%%i"
echo [INFO] previous run dir exists -^> moving to instwuchang_%TAG%_old_%TS%
move "%RUN%" "%RUN%_old_%TS%" >nul
:have_run
mkdir "%RUN%" >nul 2>&1
mkdir "%RUN%\prod" >nul 2>&1
mkdir "%RUN%\cons" >nul 2>&1

taskkill /F /IM mgpu_vrr_host.exe >nul 2>&1
taskkill /F /IM fr_harness.exe >nul 2>&1

echo ============================================================
echo  Wuchang instrumentation test  tag=%TAG%  consumer_secs=%SECS%
echo  run dir: %RUN%
echo ============================================================
echo.
echo [1/4] preflight (deployed DLL / shaders vs build)...
"%PY%" -u "%~dp0inst_2077_report.py" preflight "%RUN%" --game-dir "%GAME%" --game-exe Project_Plague-Win64-Shipping.exe
if errorlevel 1 (
  echo.
  echo [FAIL] preflight mismatch. Run deploy_wuchang_inst.bat first ^(close Wuchang^) or fix the files above.
  pause
  exit /b 1
)
echo.
echo [2/4] writing Wuchang mgpu_shim.ini and launching Wuchang via Steam...
call "%~dp0prod_wuchang_inst.bat" %TAG%
if errorlevel 1 (
  echo.
  echo [FAIL] prod_wuchang_inst failed.
  pause
  exit /b 1
)
echo.
echo ============================================================
echo  Now wait for Wuchang to start (Steam may show cloud sync):
echo    1) load a save, enter gameplay and set in-game HDR OFF [required: HDR + FG crashes Wuchang]
echo    2) set DLSS Super Resolution ON and DLSS Frame Generation ON [game FG must be ON]
echo    3) stay ~10s so the scene settles (keep Wuchang not minimized)
echo  Then return to this window and press any key to start the
echo  consumer for %SECS% seconds. Wuchang will be re-focused automatically.
echo  If the consumer log stays at "[supervisor] wait ... game_fg=0", click the Wuchang window
echo  once to bring it back to the foreground (UE disables DLSS-G when unfocused).
echo ============================================================
pause
echo.
echo [3/4] starting consumer...
call "%~dp0cons_wuchang_inst.bat" %TAG% %SECS%
echo.
echo [4/4] summary...
"%PY%" -u "%~dp0inst_2077_report.py" summary "%RUN%" --cons-log gamewuchang_consumer.log --game-exe Project_Plague-Win64-Shipping.exe
echo.
echo [DONE] logs: %RUN%
echo        prod: %RUN%\prod   cons: %RUN%\cons
echo        summary: %RUN%\summary.txt
echo You can close the game manually now.
pause
exit /b 0
