@echo off
rem ===========================================================================
rem  df_98 : 0.1.8x acceptance check (the game does NOT need to be running)
rem
rem  Usage:  df_98_verify.bat            -> check the newest consumer log
rem          df_98_verify.bat <log>      -> check the given log
rem
rem  Reads the consumer log + the newest metrics directory + the game-side
rem  fakerFG/producer logs and prints [ ok ] / [FAIL] / [info] per invariant.
rem  Exit 0 = all checks passed.
rem
rem  This script does NOT run the consumer, which is why it is in the linter's
rem  SKIP list (tests/df_scripts/check.py).
rem ===========================================================================
setlocal EnableExtensions
call "%~dp0df__env.bat" >nul 2>&1
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0df_98_verify.ps1" %*
set "RC=%ERRORLEVEL%"
echo.
if "%RC%"=="0" ( echo [verify] RESULT: PASS ) else ( echo [verify] RESULT: FAIL ^(rc=%RC%^) )
pause
endlocal
exit /b %RC%
