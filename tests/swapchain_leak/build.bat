@echo off
rem ===========================================================================
rem  swapchain_leak: plain DXGI flip chain, no XeSS-FG / XeLL imports at all.
rem     build.bat <repo-win-path> <source-file.cpp>
rem  Must run from the directory that holds the .cpp (scripts/build_m0.sh stages
rem  the sources there, because cl.exe cannot use a UNC path as its cwd).
rem ===========================================================================
setlocal
set "REPO=%~1"
set "SRC=%~2"
if "%SRC%"=="" set "SRC=swapchain_leak.cpp"

set "VSDIR=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools"
if not exist "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" (
  echo [build] vcvars64.bat not found under "%VSDIR%"
  exit /b 1
)
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1
if errorlevel 1 ( echo [build] vcvars64.bat failed & exit /b 1 )
echo [build] compiler:
where cl

cl /nologo /std:c++17 /EHsc /O2 /MD /W3 /utf-8 /permissive- /D_CRT_SECURE_NO_WARNINGS /DNOMINMAX ^
  "%~dp0%SRC%" ^
  /Fe:"%~n2.exe" /Fo:"%~n2.obj" ^
  /link d3d12.lib dxgi.lib d3dcompiler.lib psapi.lib winmm.lib user32.lib

if errorlevel 1 (
  echo [build] FAILED
  exit /b 1
)
echo [build] OK -^> %CD%\%~n2.exe
exit /b 0
