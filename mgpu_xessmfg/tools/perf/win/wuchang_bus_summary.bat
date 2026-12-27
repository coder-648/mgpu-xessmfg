@echo off
chcp 65001 >nul
setlocal EnableExtensions
rem 重新生成/查看 bus 回归 summary（run_wuchang_bus_inst 结束时已自动跑一次）
set "RUN=%~dp0logs\instwuchang_bus"
set "PY="
if exist "G:\Python\Python310\python.exe" set "PY=G:\Python\Python310\python.exe"
if not defined PY (
  for /f "delims=" %%I in ('where python 2^>nul') do if not defined PY set "PY=%%I"
)
if not defined PY (echo [FAIL] python.exe not found & pause & exit /b 1)
"%PY%" -u "%~dp0inst_2077_report.py" summary "%RUN%" --cons-log gamewuchang_consumer.log --game-exe Project_Plague-Win64-Shipping.exe
echo.
echo summary: %RUN%\summary.txt
pause
exit /b 0
