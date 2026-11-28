@echo off
rem ===========================================================================
rem  df__run.bat <label> <expected-game-fps> "<extra consumer args>"
rem
rem  Runs one measurement segment with the consumer in the foreground, keeps the
rem  consumer log and copies the game-side logs next to it, then waits for a key
rem  so the window can be read.
rem ===========================================================================
call "%~dp0df__env.bat"
if errorlevel 1 (
  echo.
  echo [df] preflight FAILED - fix the line^(s^) above, then run this again.
  echo.
  pause
  exit /b 1
)

set "LABEL=%~1"
set "FPS=%~2"
set "XARGS=%~3"
if "%LABEL%"=="" ( echo [df] usage: df__run.bat ^<label^> ^<fps^> "^<args^>" & pause & exit /b 2 )

for /f %%i in ('powershell -NoProfile -Command "Get-Date -Format yyyyMMdd_HHmmss"') do set "TS=%%i"
set "LOG=%DF_LOG%\%LABEL%_%TS%.log"

echo ============================================================
echo  dynamic_frame : %LABEL%
echo  expected in-game limiter : %FPS% fps
if defined DF_EXTRA echo  extra args               : %DF_EXTRA%
echo  requirements             : DLSS SR ON, DLSS FG ON
echo                             ^(our provider answers DLSS-G, so the game must
echo                              believe frame generation is enabled; the consumer
echo                              generates the extra frames itself^)
echo  log                      : %LOG%
echo.
echo  Stop early with Ctrl+Alt+End, otherwise the run ends by itself.
echo ============================================================
echo.

"%DF_EXE%" --game %GAME_NAME% %CAPTURE% %XARGS% %DF_EXTRA% > "%LOG%" 2>&1
set "RC=%ERRORLEVEL%"

echo.
echo [df] consumer exit=%RC%
copy /y "%GAME_DIR%\Cyberpunk2077_fakerFG.log"      "%DF_LOG%\%LABEL%_%TS%_fakerFG.log" >nul 2>&1
if errorlevel 1 ( echo [df] could not copy the fakerFG log ^(the game is writing it^) - run df_99 after closing the game )
copy /y "%GAME_DIR%\Cyberpunk2077_mfg_producer.log" "%DF_LOG%\%LABEL%_%TS%_producer.log" >nul 2>&1
if errorlevel 1 ( echo [df] could not copy the producer log ^(the game is writing it^) - run df_99 after closing the game )
rem  Provider mode needs the game to call DLSS-G, which only happens with in-game frame
rem  generation ON. If the consumer never saw a publication, this run has no inputs at all.
findstr /c:"no producer publication yet" "%LOG%" >nul 2>&1
if not errorlevel 1 (
  echo.
  echo [df] ============================================================
  echo [df] WARNING: the consumer saw NO producer publication.
  echo [df]   provider mode ^(FgInput=DLSSG^) needs DLSS Frame Generation ON in the
  echo [df]   game ^(and DLSS Super Resolution ON^). This run is not usable.
  echo [df] ============================================================
)
echo [df] logs : %DF_LOG%
echo.
pause
