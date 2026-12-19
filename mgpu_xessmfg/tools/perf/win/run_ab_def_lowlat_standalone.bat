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
set "MGPU_WGC_PROFILE=lowlat"
set "MGPU_WGC_LANE=1"
set "MGPU_WGC_POLL=1"
set "MGPU_WGC_POLL_MS=2"
set "MGPU_WGC_QUEUE=0"
echo ============================================================
echo  DEF LOW-LATENCY: WGC poll=1 (2ms) + input queue OFF (max latency floor)
echo  WARNING: gap/judder may come back; use only as latency floor A/B.
echo  Duration: 90s. Do NOT run other tools while this window is active.
echo ============================================================
python -u run_ab_2077.py --run DEF --seconds 90 --note standalone_lowlat
if errorlevel 1 (
  echo [FAIL] run_ab_2077.py failed, rc=%errorlevel%
) else (
  echo [OK] Run complete.
  echo   live log : E:\mgpu_trackb_test\logs\game2077\game2077_consumer.log
  echo   archived : E:\mgpu_trackb_test\logs\ab2077\DEF_*.summary.txt
)
echo.
echo Tell the agent the lowlat run is finished.
pause
