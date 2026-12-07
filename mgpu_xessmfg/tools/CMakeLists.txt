add_executable(mgpu_probe probe/probe.cpp)
target_link_libraries(mgpu_probe PRIVATE mgpu_core)
# P0-3：probe 作为发布门禁（ctest 里也跑；失败即阻止打包）
add_test(NAME mgpu_probe COMMAND mgpu_probe)

# P6-4：外壳 CLI（规划/回显；不执行安装、不启动游戏）
add_executable(mgpu_cli shell/mgpu_cli.cpp)
target_link_libraries(mgpu_cli PRIVATE mgpu_core)
add_test(NAME mgpu_cli_smoke COMMAND mgpu_cli ini)
add_test(NAME mgpu_cli_launch COMMAND mgpu_cli launch game.exe --arg="a b")
# 块 24：叠加窗口/OSD 规划回显（点击穿透 / relay / layered / 锚点）
add_test(NAME mgpu_cli_overlay COMMAND mgpu_cli overlay)
add_test(NAME mgpu_cli_overlay_relay COMMAND mgpu_cli overlay relay)
add_test(NAME mgpu_cli_overlay_osd COMMAND mgpu_cli overlay osd 100 50 120)
