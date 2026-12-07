# CMake generated Testfile for 
# Source directory: /home/cainiao/m_local/mgpu/mgpu_xessmfg/tools
# Build directory: /home/cainiao/m_local/mgpu/mgpu_xessmfg/build-verify/tools
# 
# This file includes the relevant testing commands required for 
# testing this directory and lists subdirectories to be tested as well.
add_test(mgpu_probe "/home/cainiao/m_local/mgpu/mgpu_xessmfg/build-verify/tools/mgpu_probe")
set_tests_properties(mgpu_probe PROPERTIES  _BACKTRACE_TRIPLES "/home/cainiao/m_local/mgpu/mgpu_xessmfg/tools/CMakeLists.txt;4;add_test;/home/cainiao/m_local/mgpu/mgpu_xessmfg/tools/CMakeLists.txt;0;")
add_test(mgpu_cli_smoke "/home/cainiao/m_local/mgpu/mgpu_xessmfg/build-verify/tools/mgpu_cli" "ini")
set_tests_properties(mgpu_cli_smoke PROPERTIES  _BACKTRACE_TRIPLES "/home/cainiao/m_local/mgpu/mgpu_xessmfg/tools/CMakeLists.txt;9;add_test;/home/cainiao/m_local/mgpu/mgpu_xessmfg/tools/CMakeLists.txt;0;")
add_test(mgpu_cli_launch "/home/cainiao/m_local/mgpu/mgpu_xessmfg/build-verify/tools/mgpu_cli" "launch" "game.exe" "--arg=\"a b\"")
set_tests_properties(mgpu_cli_launch PROPERTIES  _BACKTRACE_TRIPLES "/home/cainiao/m_local/mgpu/mgpu_xessmfg/tools/CMakeLists.txt;10;add_test;/home/cainiao/m_local/mgpu/mgpu_xessmfg/tools/CMakeLists.txt;0;")
add_test(mgpu_cli_overlay "/home/cainiao/m_local/mgpu/mgpu_xessmfg/build-verify/tools/mgpu_cli" "overlay")
set_tests_properties(mgpu_cli_overlay PROPERTIES  _BACKTRACE_TRIPLES "/home/cainiao/m_local/mgpu/mgpu_xessmfg/tools/CMakeLists.txt;12;add_test;/home/cainiao/m_local/mgpu/mgpu_xessmfg/tools/CMakeLists.txt;0;")
add_test(mgpu_cli_overlay_relay "/home/cainiao/m_local/mgpu/mgpu_xessmfg/build-verify/tools/mgpu_cli" "overlay" "relay")
set_tests_properties(mgpu_cli_overlay_relay PROPERTIES  _BACKTRACE_TRIPLES "/home/cainiao/m_local/mgpu/mgpu_xessmfg/tools/CMakeLists.txt;13;add_test;/home/cainiao/m_local/mgpu/mgpu_xessmfg/tools/CMakeLists.txt;0;")
add_test(mgpu_cli_overlay_osd "/home/cainiao/m_local/mgpu/mgpu_xessmfg/build-verify/tools/mgpu_cli" "overlay" "osd" "100" "50" "120")
set_tests_properties(mgpu_cli_overlay_osd PROPERTIES  _BACKTRACE_TRIPLES "/home/cainiao/m_local/mgpu/mgpu_xessmfg/tools/CMakeLists.txt;14;add_test;/home/cainiao/m_local/mgpu/mgpu_xessmfg/tools/CMakeLists.txt;0;")
