@echo off
rem ===========================================================================
rem  dynamic_frame / CP2077 test environment + preflight
rem
rem  df_test\ must live next to the game exe (bin\x64\df_test\).
rem  Every df_*.bat calls this. Deliberately NO setlocal: the caller needs the
rem  variables (DF_EXE / DF_LOG / CAPTURE / GAME_*) after the call.
rem
rem  Exit code 0 = ready to run, 1 = fix the printed line first.
rem ===========================================================================
set "DF_DIR=%~dp0"
set "GAME_DIR=%~dp0.."
set "GAME_EXE=%GAME_DIR%\Cyberpunk2077.exe"
set "GAME_NAME=Cyberpunk2077.exe"
set "DF_EXE=%DF_DIR%dynamic_frame.exe"
set "DF_LOG=%DF_DIR%logs"
rem  Measured-good capture recipe (same as run_3x.bat / ab__env.bat).
rem  A caller may pre-set CAPTURE (e.g. to add ui for the UI-cost group); only default it.
if not defined CAPTURE set "CAPTURE=--streams=mv,depth --overlay-layered --wgc-minint 0 --pool 4 --latency 1 --fg-rt-mode auto --report 40"

set "DF_RC=0"
rem  DF_DEPLOY_RC only covers the files/ini/aliases (a broken deployment).
rem  DF_RC additionally requires the runtime preconditions (game running, no second
rem  consumer). df_00 reports them separately so "the game is not started yet" does not
rem  look like a broken install; the run scripts still need DF_RC == 0.
set "DF_DEPLOY_RC=0"
if not exist "%DF_LOG%\" mkdir "%DF_LOG%" >nul 2>&1

if not exist "%DF_EXE%"                              ( echo [df] MISSING "%DF_EXE%" & set "DF_DEPLOY_RC=1" )
if not exist "%GAME_EXE%"                            ( echo [df] MISSING "%GAME_EXE%" & set "DF_DEPLOY_RC=1" )
if not exist "%GAME_DIR%\fakerFG.ini"                ( echo [df] MISSING fakerFG.ini & set "DF_DEPLOY_RC=1" )
if not exist "%GAME_DIR%\xess_mfg_producer.dll"      ( echo [df] MISSING xess_mfg_producer.dll & set "DF_DEPLOY_RC=1" )
if not exist "%GAME_DIR%\dxgi.dll"                   ( echo [df] MISSING dxgi.dll & set "DF_DEPLOY_RC=1" )
if not exist "%GAME_DIR%\nvngx_dlssg.dll"            ( echo [df] MISSING nvngx_dlssg.dll & set "DF_DEPLOY_RC=1" )
if not exist "%GAME_DIR%\fakerFG.dll"                ( echo [df] MISSING fakerFG.dll & set "DF_DEPLOY_RC=1" )

rem  fakerFG.ini must be the dynamic_frame flavor and must publish (Capture).
findstr /i /b /c:"Flavor=dynamic_frame" "%GAME_DIR%\fakerFG.ini" >nul 2>&1
if errorlevel 1 ( echo [df] fakerFG.ini is not Flavor=dynamic_frame - redeploy the package & set "DF_DEPLOY_RC=1" )
findstr /i /b /c:"FgOutput=Capture" "%GAME_DIR%\fakerFG.ini" >nul 2>&1
if errorlevel 1 ( echo [df] fakerFG.ini must say FgOutput=Capture & set "DF_DEPLOY_RC=1" )

rem  dlssg_sm86 grabs nvngx_dlssg.dll through version.dll and breaks the chain.
if exist "%GAME_DIR%\version.dll" ( echo [df] version.dll present - it is dlssg_sm86, disable it first & set "DF_DEPLOY_RC=1" )

rem  A partially overwritten set (e.g. an earlier deploy with the game running) shows up
rem  here and is what a version/flavor mismatch looks like from the outside.
fc /b "%GAME_DIR%\dxgi.dll"        "%GAME_DIR%\fakerFG.dll" >nul 2>&1
if errorlevel 1 ( echo [df] dxgi.dll differs from fakerFG.dll - redeploy & set "DF_DEPLOY_RC=1" )
fc /b "%GAME_DIR%\nvngx_dlssg.dll" "%GAME_DIR%\fakerFG.dll" >nul 2>&1
if errorlevel 1 ( echo [df] nvngx_dlssg.dll differs from fakerFG.dll - redeploy & set "DF_DEPLOY_RC=1" )

set "DF_RC=%DF_DEPLOY_RC%"

rem  ---- runtime preconditions (only needed by df_01..df_07) -------------------
tasklist /fi "imagename eq %GAME_NAME%" 2>nul | find /i "%GAME_NAME%" >nul
if errorlevel 1 ( echo [df] %GAME_NAME% is NOT running: start it, load a save, set the fps limiter & set "DF_RC=1" )
tasklist /fi "imagename eq dynamic_frame.exe" 2>nul | find /i "dynamic_frame.exe" >nul
if not errorlevel 1 ( echo [df] dynamic_frame.exe already running - stop it with Ctrl+Alt+End first & set "DF_RC=1" )
tasklist /fi "imagename eq lock_frame.exe" 2>nul | find /i "lock_frame.exe" >nul
if not errorlevel 1 ( echo [df] lock_frame.exe is running - stop it first & set "DF_RC=1" )

exit /b %DF_RC%
