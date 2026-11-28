@echo off
rem ===========================================================================
rem  df_00 : deployment / environment check.
rem
rem  Two independent verdicts:
rem    deployment : files, fakerFG.ini flavor, the three identical aliases, no version.dll
rem    runtime    : game running, no second consumer  (only needed by df_01..df_07)
rem
rem  You can run this before starting the game: deployment OK + runtime "NOT ready"
rem  is the expected state then.
rem ===========================================================================
setlocal EnableExtensions
call "%~dp0df__env.bat"
set "ENV_RC=%DF_RC%"

echo ============================================================
echo  dynamic_frame / CP2077 deployment check
echo ============================================================
echo  game dir : %GAME_DIR%
echo  consumer : %DF_EXE%
echo  logs     : %DF_LOG%
echo.

echo  [files]
for %%f in (fakerFG.dll dxgi.dll nvngx_dlssg.dll xess_mfg_producer.dll fakerFG.ini libxess_fg.dll libxell.dll) do (
  if exist "%GAME_DIR%\%%f" ( echo    OK      %%f ) else ( echo    MISSING %%f )
)
for %%f in (dynamic_frame.exe dynamic_frame_ui.exe) do (
  if exist "%DF_DIR%%%f" ( echo    OK      df_test\%%f ) else ( echo    MISSING df_test\%%f )
)
echo.

echo  [fakerFG.ini]
findstr /i /b /c:"Flavor=" /c:"FgInput=" /c:"FgOutput=" /c:"StreamPercent=" /c:"TransportSlots=" /c:"UiPatch=" /c:"HudlessStream=" "%GAME_DIR%\fakerFG.ini"
echo.

echo  [processes]
tasklist /fi "imagename eq Cyberpunk2077.exe" 2>nul | find /i "Cyberpunk2077.exe" >nul
if errorlevel 1 ( echo    game     : NOT running ) else ( echo    game     : running )
tasklist /fi "imagename eq dynamic_frame.exe" 2>nul | find /i "dynamic_frame.exe" >nul
if errorlevel 1 ( echo    consumer : not running ) else ( echo    consumer : running )
tasklist /fi "imagename eq lock_frame.exe" 2>nul | find /i "lock_frame.exe" >nul
if errorlevel 1 ( echo    lock_frame: not running ) else ( echo    lock_frame: RUNNING - stop it )
echo.

echo  [in-game frame generation]
if exist "%GAME_DIR%\Cyberpunk2077_fakerFG.log" (
  rem  CP2077 drives DLSS-G through Streamline (sl.interposer -> sl_dlss_g), not the NGX
  rem  thunk, so the signal is the sl_dlss_g plugin being loaded / the game asking for it.
  findstr /c:"game requested DLSS-G" /c:"sl_dlss_g" "%GAME_DIR%\Cyberpunk2077_fakerFG.log" >nul 2>&1
  if errorlevel 1 (
    echo    FG       : NOT seen - turn DLSS Frame Generation ON in the game
    echo               ^(Streamline only loads sl_dlss_g when FG is enabled^)
  ) else (
    echo    FG       : seen ^(Streamline loaded sl_dlss_g / the game asked for DLSS-G^)
  )
) else (
  echo    FG       : fakerFG log not found - start the game once
)
echo.

echo  [display]
powershell -NoProfile -Command "Get-CimInstance Win32_VideoController | ForEach-Object { '   {0} | {1}' -f $_.Name, $_.DriverVersion }"
echo.

if "%DF_DEPLOY_RC%"=="0" (
  echo [df] deployment   : OK
) else (
  echo [df] deployment   : FAILED - fix the lines above, then redeploy
)
if "%ENV_RC%"=="0" (
  echo [df] runtime      : ready - you can run df_01..df_07
) else (
  echo [df] runtime      : NOT ready - see the "NOT running"/"already running" lines above
  echo [df] next step    : start Cyberpunk 2077, load a save, set the fps limiter,
  echo [df]               then run df_00 again - this check does not need the game.
)
echo.
if "%DF_DEPLOY_RC%"=="0" ( echo [df] preflight: deployment OK ) else ( echo [df] preflight: DEPLOYMENT FAILED )
echo.
pause
rem  Exit code reflects the DEPLOYMENT only; the run scripts still require a running game.
rem  `endlocal & exit` on one line so %DF_DEPLOY_RC% is expanded BEFORE the scope ends.
endlocal & exit /b %DF_DEPLOY_RC%
