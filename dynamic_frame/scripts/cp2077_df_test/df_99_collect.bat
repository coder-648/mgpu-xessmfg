@echo off
rem ===========================================================================
rem  df_99 : collect every log + the machine info into one folder, so the whole
rem          test set can be handed over in a single directory.
rem ===========================================================================
setlocal EnableExtensions
call "%~dp0df__env.bat" >nul 2>&1

for /f %%i in ('powershell -NoProfile -Command "Get-Date -Format yyyyMMdd_HHmmss"') do set "TS=%%i"
set "OUT=%DF_LOG%\collect_%TS%"
mkdir "%OUT%" >nul 2>&1

copy /y "%DF_LOG%\*.log" "%OUT%\" >nul 2>&1
copy /y "%GAME_DIR%\Cyberpunk2077_fakerFG.log"      "%OUT%\game_fakerFG.log" >nul 2>&1
copy /y "%GAME_DIR%\Cyberpunk2077_mfg_producer.log" "%OUT%\game_producer.log" >nul 2>&1
copy /y "%GAME_DIR%\fakerFG.ini"                    "%OUT%\fakerFG.ini" >nul 2>&1
rem  ---- metrics (this round) ----------------------------------------------------
rem  consumer: <df_test>\metrics\<stamp>\{run.json,windows.jsonl,events.jsonl[,frames.jsonl]}
rem             once per run; run.json carries args/config/expect, so it is self-describing.
rem  producer: <game>\Cyberpunk2077_metrics.jsonl (wall clock lets a multi-run session be split)
if exist "%DF_DIR%metrics\" (
  xcopy /i /e /y "%DF_DIR%metrics" "%OUT%\metrics" >nul 2>&1
)
copy /y "%GAME_DIR%\Cyberpunk2077_metrics.jsonl" "%OUT%\producer_metrics.jsonl" >nul 2>&1


(
  echo dynamic_frame CP2077 test collection %TS%
  echo.
  echo [video]
  powershell -NoProfile -Command "Get-CimInstance Win32_VideoController | ForEach-Object { '{0} | {1}' -f $_.Name, $_.DriverVersion }"
  echo.
  echo [cpu / os]
  powershell -NoProfile -Command "Get-CimInstance Win32_Processor | ForEach-Object { $_.Name }; (Get-CimInstance Win32_OperatingSystem).Caption"
  echo.
  echo [files]
  dir /b "%GAME_DIR%\fakerFG.dll" "%GAME_DIR%\dxgi.dll" "%GAME_DIR%\nvngx_dlssg.dll" "%GAME_DIR%\xess_mfg_producer.dll" "%DF_EXE%"
  echo.
  echo [hashes]
  powershell -NoProfile -Command "Get-FileHash '%GAME_DIR%\fakerFG.dll','%GAME_DIR%\xess_mfg_producer.dll','%DF_EXE%' -Algorithm MD5 | ForEach-Object { '{0}  {1}' -f $_.Hash, $_.Path }"
) > "%OUT%\system.txt" 2>&1

echo [df] collected -^> %OUT%
echo.
pause
endlocal
