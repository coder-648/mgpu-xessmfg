@echo off
chcp 65001 >nul
setlocal EnableExtensions
rem ============================================================
rem  prod_pbz.bat [tag] -- configure + launch PBZ via Steam.
rem  Thin wrapper: Steam-launched games ignore launcher env, so the real
rem  work (merge producer MGPU_* into <PBZ>\mgpu_shim.ini, launch with
rem  "steam.exe -applaunch 4115450") lives in prod_pbz_inst.bat.
rem  Deploy files first with deploy_pbz_inst.bat.
rem ============================================================
call "%~dp0prod_pbz_inst.bat" %*
exit /b %errorlevel%

