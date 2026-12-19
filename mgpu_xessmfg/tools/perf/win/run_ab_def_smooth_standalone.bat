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
set "MGPU_WGC_PROFILE=smooth"
echo ============================================================
echo  DEF SMOOTH: WGC profile=smooth (queue max3 + poll 1ms)
echo  Highest latency (~110ms), steady 0 gap.
echo  Duration: 90s. Do NOT run other tools while this window is active.
echo ============================================================
python -u run_ab_2077.py --run DEF --seconds 90 --note standalone_smooth
if errorlevel 1 (
  echo [FAIL] run_ab_2077.py failed, rc=%errorlevel%
) else (
  echo [OK] Run complete.
  echo   live log : E:\mgpu_trackb_test\logs\game2077\game2077_consumer.log
  echo   archived : E:\mgpu_trackb_test\logs\ab2077\DEF_*.summary.txt
)
echo.
echo Tell the agent the smooth run is finished.
pause
