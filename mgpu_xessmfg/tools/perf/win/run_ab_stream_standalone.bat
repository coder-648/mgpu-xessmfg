@echo off
chcp 65001 >nul
setlocal EnableExtensions
cd /d "%~dp0"
tasklist /FI "IMAGENAME eq Cyberpunk2077.exe" 2>nul | find /i "Cyberpunk2077.exe" >nul
if errorlevel 1 (
  echo [FAIL] Cyberpunk2077.exe is not running. Start the game with prod_2077.bat first.
  pause
  exit /b 1
)
echo ============================================================
echo  STREAM colour A/B: producer same-slot colour stream (no WGC capture)
echo  Duration: 90s. Do NOT run other tools while this window is active.
echo ============================================================
python -u run_ab_2077.py --run STREAM --seconds 90 --note standalone_stream
echo.
echo Tell the agent the STREAM run is finished.
pause
