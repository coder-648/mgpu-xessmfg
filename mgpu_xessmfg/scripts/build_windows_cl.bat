@echo off
rem ===========================================================================
rem  mgpu_xessmfg / scripts / build_windows_cl.bat
rem  Fallback: NO CMake. Build core + smoke probe directly with cl.
rem  Requires: VS2022 Build Tools (C++ workload).
rem ===========================================================================
setlocal
cd /d "%~dp0\.."
if not defined MGPU_VSDIR set "MGPU_VSDIR=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools"
call "%MGPU_VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1
if errorlevel 1 ( echo [cl] vcvars64 not found & exit /b 1 )

if not exist build-cl mkdir build-cl
cl /nologo /std:c++17 /EHsc /O2 /MD /W3 /utf-8 /permissive- ^
  /I"include" /I"third_party\mgpu_shared" ^
  src\fsm.cpp src\frame_ring.cpp tools\probe\probe.cpp ^
  /Fe:build-cl\mgpu_probe.exe /Fo:build-cl\
if errorlevel 1 ( echo [cl] build FAILED & exit /b 1 )

echo [cl] probe ...
build-cl\mgpu_probe.exe
if errorlevel 1 ( echo [cl] probe FAILED & exit /b 1 )
echo [cl] OK

