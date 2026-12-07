@echo off
rem ===========================================================================
rem  mgpu_xessmfg / scripts / build_windows.bat
rem  Build + run offline tests + smoke probe on Windows (no game, no GPU).
rem  Requires: cmake in PATH (recommended) OR VS2022 Build Tools (cl fallback).
rem  Usage: double-click, or from cmd: scripts\build_windows.bat
rem ===========================================================================
setlocal
cd /d "%~dp0\.."

where cmake >nul 2>&1
if errorlevel 1 (
  echo [build] cmake not found in PATH - using cl fallback
  call "%~dp0build_windows_cl.bat"
  exit /b %errorlevel%
)

echo [build] configure ...
cmake --preset windows-x64
if errorlevel 1 ( echo [build] configure FAILED & exit /b 1 )

echo [build] build ...
cmake --build --preset windows-x64
if errorlevel 1 ( echo [build] build FAILED & exit /b 1 )

echo [build] ctest ...
ctest --preset windows-x64
if errorlevel 1 ( echo [build] ctest FAILED & exit /b 1 )

echo [build] probe ...
"build-win\Release\mgpu_probe.exe"
if errorlevel 1 ( echo [build] probe FAILED & exit /b 1 )

echo [build] OK

