@echo off
setlocal EnableExtensions
rem ============================================================
rem  pbz_reflex_toggle.bat -- toggle fakenvapi Reflex/LatencyFlex for PBZ
rem   usage:  pbz_reflex_toggle.bat off   (force_reflex=1 -> disable Reflex/LatencyFlex)
rem           pbz_reflex_toggle.bat on    (restore original ini)
rem   backs up fakenvapi.ini -> fakenvapi.ini.mgpu_bak on first run
rem ============================================================
set "INI=F:\steam\steamapps\common\PBZ\ProjectPBZ\Binaries\Win64\fakenvapi.ini"
set "MODE=%~1"
if "%MODE%"=="" set "MODE=off"
if not exist "%INI%" (echo [FAIL] %INI% not found & exit /b 1)
if not exist "%INI%.mgpu_bak" copy /y "%INI%" "%INI%.mgpu_bak" >nul
if /I "%MODE%"=="off" (
  powershell -NoProfile -Command "(Get-Content -Raw '%INI%') -replace 'force_reflex\s*=\s*\d','force_reflex=1' | Set-Content -NoNewline '%INI%'"
  echo [OK] force_reflex=1 (Reflex/LatencyFlex disabled; backup %INI%.mgpu_bak)
) else (
  copy /y "%INI%.mgpu_bak" "%INI%" >nul
  echo [OK] restored original fakenvapi.ini
)
powershell -NoProfile -Command "Select-String -Path '%INI%' -Pattern 'force_reflex|force_latencyflex|latencyflex_mode' | ForEach-Object { $_.Line }"
exit /b 0
