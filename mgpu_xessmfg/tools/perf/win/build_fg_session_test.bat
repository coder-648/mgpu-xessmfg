@echo off
setlocal EnableExtensions
cd /d "%~dp0"
set "TEST=E:\mgpu_trackb_test"
set "SRC=%TEST%\src"
set "OUT=%TEST%\bench"
call "%TEST%\env_setup.bat" >nul 2>&1
where cl >nul 2>&1 || (echo [FAIL] cl.exe not in PATH & exit /b 1)
cl /nologo /O2 /std:c++17 /EHsc /utf-8 /W3 /MD ^
   /I "%SRC%\include" /I "%SRC%\third_party\mgpu_contract" /I "%SRC%\third_party" /I "%SRC%\src" ^
   "%SRC%\tools\perf\win\test_fg_session.cpp" ^
   "%SRC%\src\transport\fg_bus_win.cpp" ^
   "%SRC%\src\runtime\fg_peer_win.cpp" ^
   "%SRC%\src\runtime\fg_producer_sup_win.cpp" ^
   "%SRC%\src\runtime\fg_supervisor_win.cpp" ^
   "%SRC%\src\runtime\fg_worker_win.cpp" ^
   /Fe:"%OUT%\test_fg_session.exe"
if errorlevel 1 (echo [FAIL] compile & exit /b 1)
echo [OK] %OUT%\test_fg_session.exe
exit /b 0
