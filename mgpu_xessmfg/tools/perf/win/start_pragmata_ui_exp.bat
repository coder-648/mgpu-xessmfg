@echo off
chcp 65001 >nul
rem ============================================================
rem  UI 合成实验（opt-in）：UI 原图并行传输 + uiMode=2
rem    MGPU_UI_OFF=0 / MGPU_OWN_UI_MODE=2 / MGPU_UI8=1
rem    默认定论 = UI 合成关闭；本 bat 只用于性能开销实验
rem ============================================================
setlocal EnableExtensions
set "MGPU_UI_OFF=0"
set "MGPU_OWN_UI_MODE=2"
set "MGPU_UI8=1"
call "%~dp0start_pragmata_live.bat" game
