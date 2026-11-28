@echo off
rem ===========================================================================
rem  dynamic_frame.exe build: WGC 颜色 + marker 精确配对 + 固定倍率 2x / 3x / 4x。
rem     build.bat <repo-win-path>
rem  需要 XeSS-FG / XeLL 的 import lib，以及 D3D11/WinRT。
rem ===========================================================================
setlocal
set "REPO=%~1"
if "%REPO%"=="" ( echo usage: build.bat ^<repo^> & exit /b 1 )

set "VSDIR=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools"
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1
if errorlevel 1 ( echo [build] vcvars64 failed & exit /b 1 )

echo [build] compiler:
where cl

if not exist "%~dp0modules" (
  echo [build] modules\ is missing - dynamic_frame.cpp is only the module index
  exit /b 1
)

rc /nologo /fo "%~dp0dynamic_frame.res" "%~dp0dynamic_frame.rc"
if errorlevel 1 ( echo [build] rc failed & exit /b 1 )

cl /nologo /std:c++17 /EHsc /O2 /MD /W3 /utf-8 /permissive- ^
  /D_CRT_SECURE_NO_WARNINGS /DNOMINMAX /DMGPU_FG_OF=1 ^
  /I"%~dp0." ^
  /I"%~dp0include" ^
  /I"%REPO%\third_party\xess\inc" ^
  /I"%REPO%\third_party\ffx\include" ^
  "%~dp0dynamic_frame.cpp" "%~dp0dynamic_frame.res" ^
  /Fe:dynamic_frame.exe /Fo:dynamic_frame.obj ^
  /link /MAP:dynamic_frame.map /LIBPATH:"%REPO%\third_party\xess\lib" ^
  /LIBPATH:"%REPO%\third_party\ffx\lib" ^
  ffx_opticalflow_x64.lib ffx_backend_dx12_x64.lib ^
  libxell.lib d3d11.lib d3d12.lib dxgi.lib dcomp.lib d3dcompiler.lib runtimeobject.lib user32.lib gdi32.lib pdh.lib

if errorlevel 1 ( echo [build] FAILED & exit /b 1 )
echo [build] OK -^> %CD%\dynamic_frame.exe
exit /b 0
