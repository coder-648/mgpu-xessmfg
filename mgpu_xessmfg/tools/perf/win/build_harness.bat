@echo off
rem ============================================================================
rem  构建复现台进�? A：假 fakerFG（fr_harness.exe�?
rem ============================================================================
setlocal EnableExtensions
cd /d "%~dp0"
set "TEST=E:\mgpu_trackb_test"
set "SRC=%TEST%\src"
set "OUT=%TEST%\bench"
call "%TEST%\env_setup.bat" >nul 2>&1
where cl >nul 2>&1 || (echo [FAIL] cl.exe not in PATH & exit /b 1)

cl /nologo /O2 /std:c++17 /EHsc /utf-8 /W3 /MD ^
   /I "%SRC%\include" ^
   /I "%SRC%\third_party\mgpu_contract" ^
   /I "%SRC%\third_party" ^
   /I "%SRC%\src" ^
   /I "%SRC%\third_party\dlss\include" ^
   "%SRC%\tools\fm_fakefg_win.cpp" ^
   "%SRC%\src\transport\fg_link_win.cpp" ^
   "%SRC%\src\transport\fg_bus_win.cpp" ^
   "%SRC%\src\runtime\fg_peer_win.cpp" ^
   "%SRC%\src\runtime\fg_producer_sup_win.cpp" ^
   "%SRC%\src\runtime\fg_governor_win.cpp" ^
   /Fe:"%OUT%\fr_harness.exe" ^
   d3d12.lib dxgi.lib d3dcompiler.lib user32.lib gdi32.lib
if errorlevel 1 (echo [FAIL] compile & exit /b 1)
echo [OK] %OUT%\fr_harness.exe
exit /b 0
