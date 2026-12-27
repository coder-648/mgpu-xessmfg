@echo off
chcp 65001 >nul
setlocal EnableExtensions
rem ============================================================
rem  longrun_pbz.bat -- PBZ(UE5 SL lane) 长跑稳定性测试
rem
rem  运行前准备（一次性）：
rem    1) PBZ 从 Steam 启动（不要直接双击 PBZ.exe，会被拒/需 Steam）
rem    2) 载入存档 -> 打开 DLSS 超分辨率 + DLSS 帧生成 -> 进到游戏画面
rem    3) 已用 redeploy_pbz.bat 部署最新 dxgi/nvngx/fakerFG + xess_mfg_producer.dll
rem       （游戏目录 mgpu_shim.ini 含 MGPU_FR_CODEC=1；fr_codec.cfg=1）
rem
rem  用法:  longrun_pbz.bat [秒数]    默认 600 (=10 分钟)
rem  产出:  logs\gamepbz_longrun_<ts>\gamepbz_consumer.log
rem ============================================================
set "TEST=%~dp0"
set "SECS=%~1"
if "%SECS%"=="" set "SECS=600"
set "TS=%DATE:~0,4%%DATE:~5,2%%DATE:~8,2%_%TIME:~0,2%%TIME:~3,2%%TIME:~6,2%"
set "TS=%TS: =0%"
set "MGPU_LOG_DIR=%TEST%logs\gamepbz_longrun_%TS%"
if not exist "%MGPU_LOG_DIR%" mkdir "%MGPU_LOG_DIR%"
set "MGPU_HOST_SECS=%SECS%"

echo ============================================================
echo  PBZ long-run : %SECS% s
echo  log dir      : %MGPU_LOG_DIR%
echo  keep PBZ in gameplay (DLSS SR ON + DLSS FG ON)
echo ============================================================

rem UE drops DLSS-G when the window is not foreground -> keep PBZ foreground the whole run
if exist "%TEST%focus_pbz.ps1" start "" /min powershell -NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File "%TEST%focus_pbz.ps1" -Delay 2 -Total %SECS%

call "%TEST%cons_pbz.bat"

echo.
echo ==================== long-run done ====================
echo log dir: %MGPU_LOG_DIR%
dir /b "%MGPU_LOG_DIR%"
echo =======================================================
