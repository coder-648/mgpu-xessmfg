@echo off
chcp 65001 >nul
setlocal EnableExtensions
rem ============================================================
rem  wuchang_bus_kill_worker.bat -- 杀掉当前 bus 会话的 ACTIVE worker
rem    （测热备提升：S 不动，应出现 [sup] standby reuse sid=.. (hot swap) + 快速恢复；
rem      consumer 运行期间可重复执行，每次杀最新 ACTIVE pid）。
rem  用法：run_wuchang_bus_inst.bat 的 consumer 运行中，另开窗口运行本脚本。
rem ============================================================
set "LOG=%~dp0logs\instwuchang_bus\cons\gamewuchang_consumer.log"
if not exist "%LOG%" (
  echo [FAIL] consumer log not found: %LOG%
  echo        先运行 run_wuchang_bus_inst.bat 并等 consumer 进入 ACTIVE。
  pause & exit /b 1
)
set "PID="
for /f "tokens=4" %%A in ('findstr /C:"[sup] ACTIVE sid=" "%LOG%"') do set "PID=%%A"
if defined PID set "PID=%PID:~4%"
if not defined PID (
  echo [FAIL] no '[sup] ACTIVE sid=.. pid=..' line in %LOG%
  pause & exit /b 1
)
echo [kill] taskkill /F /PID %PID%   (当前 ACTIVE worker；S/supervisor 不动)
taskkill /F /PID %PID%
if errorlevel 1 (
  echo [WARN] taskkill failed (pid 可能已退出)
) else (
  echo [OK] killed worker pid=%PID%；看日志里的 standby reuse / present ready
)
pause
exit /b 0
