@echo off
chcp 65001 >nul
rem stop persistent Wuchang supervisor + its workers (early/live mode)
taskkill /F /IM mgpu_vrr_host.exe >nul 2>&1
echo [OK] mgpu supervisor/worker stopped
exit /b 0
