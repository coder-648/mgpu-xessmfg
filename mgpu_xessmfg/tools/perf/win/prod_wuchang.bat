@echo off
chcp 65001 >nul
setlocal EnableExtensions
rem ============================================================
rem  prod_wuchang.bat [tag] -- configure + launch Wuchang via Steam.
rem  Thin wrapper: Steam-launched games ignore launcher env, so the real
rem  work (merge producer MGPU_* into <Wuchang>\mgpu_shim.ini, launch with
rem  "steam.exe -applaunch 2277560") lives in prod_wuchang_inst.bat.
rem  Deploy files first with deploy_wuchang_inst.bat.
rem ============================================================
call "%~dp0prod_wuchang_inst.bat" %*
exit /b %errorlevel%

