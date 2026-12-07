@echo off
rem ===========================================================================
rem  mgpu_xessmfg / scripts / build_windows_products.bat
rem  Build the two products with cl (does NOT touch the game folder):
rem    build-out\mgpu_consumer.exe   display-side main
rem    build-out\fakerFG.dll         game-side bootstrap (DXGI forward + NVSDK exports)
rem  Requires: VS2022 Build Tools (C++). No CMake needed.
rem  NOTE: fakerFG.dll currently forwards only 3 dxgi create exports and has NO
rem        swapchain/Present hook yet, so it MUST NOT replace the game's dxgi.dll.
rem        This script only builds; it does not deploy.
rem ===========================================================================
setlocal
cd /d "%~dp0\.."
if not defined MGPU_VSDIR set "MGPU_VSDIR=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools"
call "%MGPU_VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1
if errorlevel 1 ( echo [products] vcvars64 not found & exit /b 1 )
if not exist build-out mkdir build-out
if not exist build-out\obj mkdir build-out\obj

set "INC=/Iinclude /Ithird_party\mgpu_shared /Ithird_party\xess\inc /Ithird_party\dlss\include /Ithird_party\streamline\include /Iproducer\faker_fg"

echo [products] mgpu_consumer.exe ...
cl /nologo /std:c++17 /EHsc /MD /utf-8 /permissive- %INC% ^
  src\runtime\consumer_main_win.cpp src\transport\wgc_capture_win.cpp ^
  src\transport\mv_ring_win.cpp src\transport\df_consumer_win.cpp ^
  src\transport\xm_consumer_win.cpp src\fsm.cpp ^
  src\fg\xess_fg_backend_win.cpp ^
  /Fe:build-out\mgpu_consumer.exe /Fo:build-out\obj\ ^
  /link d3d11.lib d3d12.lib d3dcompiler.lib dxgi.lib windowsapp.lib runtimeobject.lib psapi.lib user32.lib gdi32.lib ole32.lib
if errorlevel 1 ( echo [products] consumer FAILED & exit /b 1 )

echo [products] fakerFG.dll ...
cl /nologo /std:c++17 /EHsc /MD /utf-8 /permissive- %INC% ^
  src\runtime\producer_dll_win.cpp src\runtime\producer_runtime_win.cpp ^
  src\runtime\dxgi_hook_win.cpp ^
  src\shim\dlssg_provider_win.cpp src\shim\ngx_parameter_win.cpp ^
  src\shim\marker_stamper_win.cpp src\shim\producer_sink_win.cpp ^
  src\shim\proxy_swapchain_win.cpp src\transport\mv_ring_win.cpp ^
  /LD /Fe:build-out\fakerFG.dll /Fo:build-out\obj\ ^
  /link d3d11.lib d3d12.lib dxgi.lib
if errorlevel 1 ( echo [products] fakerFG FAILED & exit /b 1 )

echo [products] sl.interposer.dll ...
cl /nologo /std:c++17 /EHsc /MD /utf-8 /permissive- %INC% ^
  src\shim\sl_proxy_win.cpp src\shim\sl_capture_win.cpp ^
  /LD /Fe:build-out\sl.interposer.dll /Fo:build-out\obj\ ^
  /link
if errorlevel 1 ( echo [products] sl.interposer FAILED & exit /b 1 )

echo [products] xess_mfg_producer.dll ...
cl /nologo /std:c++17 /EHsc /MD /utf-8 /permissive- %INC% ^
  src\transport\xm_producer_win.cpp ^
  /LD /Fe:build-out\xess_mfg_producer.dll /Fo:build-out\obj\ ^
  /link d3d12.lib d3dcompiler.lib dxgi.lib
if errorlevel 1 ( echo [products] producer FAILED & exit /b 1 )

echo [products] OK -^> build-out\

