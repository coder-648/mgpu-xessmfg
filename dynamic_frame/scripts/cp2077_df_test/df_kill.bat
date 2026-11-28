@echo off
rem ===========================================================================
rem  df_kill : stop the consumer (same effect as Ctrl+Alt+End).
rem ===========================================================================
taskkill /f /im dynamic_frame.exe >nul 2>&1
if errorlevel 1 ( echo [df] dynamic_frame.exe was not running ) else ( echo [df] dynamic_frame.exe stopped )
echo.
pause
