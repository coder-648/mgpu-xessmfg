@echo off
setlocal EnableExtensions
rem ============================================================
rem  dump_pbz.bat -- one-click capture of raw PBZ (UE5 SL lane) dataset
rem    dump_pbz.bat        default: SL HUDless colour + MV/Depth + frame.bin(sl_raw), stream+FIFO, 1X real-only
rem    dump_pbz.bat wgc    fallback: WGC colour (may skip frames; A/B only)
rem  Optional env overrides:
rem    MGPU_DUMP_FRAMES (90) MGPU_DUMP_ARENA_MB (3072) MGPU_DUMP_DELAY_MS (10000)
rem    MGPU_HOST_SECS (28)   MGPU_DUMP_DIR (E:\mgpu_dataset\pbz_slraw_<ts>)
rem ============================================================
set "TEST=%~dp0"
set "MODE=%~1"
set "GAME=F:\steam\steamapps\common\PBZ\platform\steam"
set "SHIM_INI=%GAME%\mgpu_shim.ini"
set "TS=%DATE:~0,4%%DATE:~5,2%%DATE:~8,2%_%TIME:~0,2%%TIME:~3,2%%TIME:~6,2%"
set "TS=%TS: =0%"
if /I "%MODE%"=="wgc" goto def_wgc
if not defined MGPU_DUMP_DIR set "MGPU_DUMP_DIR=E:\mgpu_dataset\pbz_slraw_%TS%"
set "MGPU_COLOUR_PROTO=stream"
set "MGPU_STREAM_FIFO=1"
set "MGPU_SL_HUDLESS_AS_COLOUR=1"
goto def_done
:def_wgc
if not defined MGPU_DUMP_DIR set "MGPU_DUMP_DIR=E:\mgpu_dataset\pbz_wgc_%TS%"
:def_done
set "OUT=%MGPU_DUMP_DIR%"
if not exist "%OUT%" mkdir "%OUT%"
if not defined MGPU_DUMP_FRAMES set "MGPU_DUMP_FRAMES=90"
if not defined MGPU_DUMP_ARENA_MB set "MGPU_DUMP_ARENA_MB=3072"
if not defined MGPU_DUMP_DELAY_MS set "MGPU_DUMP_DELAY_MS=10000"
if not defined MGPU_HOST_SECS set "MGPU_HOST_SECS=28"
set "MGPU_DUMP_DATASET=%OUT%"
set "MGPU_DUMP_EVERY=1"
set "MGPU_OWN_DIAG=1"
rem capture in 1X real-only mode: no XeFG Execute / no interpolation; k=4 only keeps MV/Depth decode alive
set "MGPU_OWN_REAL_ONLY=1"
if not defined MGPU_HOST_FG_K set "MGPU_HOST_FG_K=4"
rem stream packet mode + PF_THREAD=1 deadlocks at startup (main stuck in pacing, worker spins skip): use single-thread
set "MGPU_PF_THREAD=0"
if not defined MGPU_LOG_DIR set "MGPU_LOG_DIR=%TEST%logs\gamepbz_dump_%TS%"
if not exist "%MGPU_LOG_DIR%" mkdir "%MGPU_LOG_DIR%"
set "MGPU_LOG_DIR=%MGPU_LOG_DIR%"

echo ============================================================
echo  output dir : %OUT%
echo  dump frames: %MGPU_DUMP_FRAMES%  arena: %MGPU_DUMP_ARENA_MB% MB  delay: %MGPU_DUMP_DELAY_MS% ms
echo  capture secs: %MGPU_HOST_SECS%   logs: %MGPU_LOG_DIR%
echo ============================================================
taskkill /F /IM mgpu_vrr_host.exe >nul 2>&1

if /I "%MODE%"=="wgc" goto mode_wgc
rem deploy HUDless-as-colour switch into game-dir mgpu_shim.ini (Steam launch ignores env)
findstr /I /C:"MGPU_SL_HUDLESS_AS_COLOUR=1" "%SHIM_INI%" >nul 2>&1
if errorlevel 1 (
  echo [deploy] append MGPU_SL_HUDLESS_AS_COLOUR=1 to %SHIM_INI%
  >>"%SHIM_INI%" echo MGPU_SL_HUDLESS_AS_COLOUR=1
)
:wait_pbz
 tasklist /FI "IMAGENAME eq PBZ.exe" 2>nul | find /I "PBZ.exe" >nul
 if not errorlevel 1 goto pbz_running
 echo [1/3] waiting for PBZ.exe: start PBZ from Steam now (mgpu_shim.ini has HUDless-as-colour)...
 timeout /t 2 /nobreak >nul
 goto wait_pbz
:pbz_running
echo [1/3] PBZ.exe detected; mode=stream+HUDless+FIFO
goto game_ready

:mode_wgc
 tasklist /FI "IMAGENAME eq PBZ.exe" 2>nul | find /I "PBZ.exe" >nul
 if not errorlevel 1 goto wgc_running
 echo [1/3] waiting for PBZ.exe: start PBZ from Steam now...
:wait_pbz2
 timeout /t 2 /nobreak >nul
 tasklist /FI "IMAGENAME eq PBZ.exe" 2>nul | find /I "PBZ.exe" >nul
 if errorlevel 1 goto wait_pbz2
:wgc_running
echo [1/3] PBZ.exe detected; mode=wgc

:game_ready
echo.
echo [2/3] In game: load save - turn DLSS Super Resolution ON + DLSS Frame Generation ON - back to gameplay
echo       IMPORTANT: keep DLSS Frame Generation ON in game menu (otherwise UE tags zero MV; 1X is handled by consumer real-only)
echo       Then press any key to start: delay %MGPU_DUMP_DELAY_MS% ms, capture %MGPU_DUMP_FRAMES% frames, auto exit in %MGPU_HOST_SECS% s
pause >nul

echo [3/3] starting consumer capture ...
rem UE disables DLSS Frame Generation when PBZ window is not foreground (SL MotionVectors become zero).
rem Bring PBZ to foreground a few seconds after starting consumer (during the delay window).
if exist "%TEST%focus_pbz.ps1" start "" /min powershell -NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File "%TEST%focus_pbz.ps1" -Delay 3 -Total 22
call "%TEST%cons_pbz.bat"
set "RC=%ERRORLEVEL%"

echo.
echo ==================== capture done ====================
set "NF=0"
for /f %%c in ('dir /b "%OUT%\f*_colour.raw" 2^>nul ^| find /c /v ""') do set "NF=%%c"
echo output dir : %OUT%
echo colour files: %NF%  (expect ~ %MGPU_DUMP_FRAMES%)
echo logs : %MGPU_LOG_DIR%
echo consumer rc=%RC%
if "%NF%"=="0" (
  echo [WARN] no colour frames captured: make sure you are in gameplay with DLSS FG ON.
) else (
  echo [OK] dataset captured. Replay: fm_fakefg --data "%OUT%" with MGPU_HARNESS_DATASET_COLOUR=1 (+ MGPU_HARNESS_RAW_SL=1/2)
)
echo ==================================================
pause
exit /b 0
