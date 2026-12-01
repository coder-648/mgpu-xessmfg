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
echo                             ^(our provider answers DLSS-G so the game must
echo                              believe FG is enabled; the consumer generates
echo                              the extra frames. Any launch order works: this
echo                              script waits up to 240 s for the game window^)
echo  log                      : %LOG%
echo.
echo  Stop early with Ctrl+Alt+End, otherwise the run ends by itself.
echo ============================================================
echo.

rem --wait-window=240（v0.1.90）：桥接本来就要"先起"。游戏还没开的时候它会等窗口，
rem 最多 240 s，所以两种顺序都能用：先跑本脚本再开游戏（推荐），或者游戏已经在跑。
"%DF_EXE%" --game %GAME_NAME% --wait-window=240 %CAPTURE% %XARGS% %DF_EXTRA% > "%LOG%" 2>&1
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
rem  v0.1.84: the consumer has exited, but THIS CONSOLE is still in the foreground. A
rem  visible console on top of the game's borderless fullscreen window forces DWM to
rem  compose, which costs the game its independent flip -> VRR black flash (measured:
rem  closing the console fixed it). Hand the foreground back to the game.
powershell -NoProfile -Command "Get-Process %GAME_NAME:.exe=% -ErrorAction SilentlyContinue | Select-Object -First 1 | ForEach-Object { (New-Object -ComObject WScript.Shell).AppActivate($_.Id) | Out-Null }" >nul 2>&1
echo [df] the game window was brought to the front (alt-tab back for this console).
echo.
pause
