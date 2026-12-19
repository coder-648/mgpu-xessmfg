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
echo  Standalone DEF run: WGC + LAGMARK=0 + PF_THREAD=1 + ratchet
echo  Duration: 90s. Do NOT run other tools while this window is active.
echo ============================================================
python -u run_ab_2077.py --run DEF --seconds 90 --note standalone_no_agent
if errorlevel 1 (
  echo [FAIL] run_ab_2077.py failed, rc=%errorlevel%
) else (
  echo [OK] Run complete.
  echo   live log : E:\mgpu_trackb_test\logs\game2077\game2077_consumer.log
  echo   archived : E:\mgpu_trackb_test\logs\ab2077\DEF_*.summary.txt
)
echo.
echo Keep this window open or tell the agent the run is finished.
pause
