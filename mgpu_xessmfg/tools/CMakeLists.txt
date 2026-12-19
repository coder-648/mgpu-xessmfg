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

# ---------------------------------------------------------------- Windows 专用
# ★ S0 探针（2026-12-11）：验证"不经 swapchain 封装、直接驱动 XeFG 内部 Execute"。
#   这是"自持呈现"（39 §17.4 路线 3）的第一块地基；不碰游戏、不开窗口。
if(WIN32 AND TARGET mgpu_win_fg)
    add_executable(mgpu_xefg_exec_probe xefg_exec_probe_win.cpp)
    target_link_libraries(mgpu_xefg_exec_probe PRIVATE mgpu_win_fg d3d12 dxgi)
    target_include_directories(mgpu_xefg_exec_probe PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/xess/inc)

    # ★ 49：XeFG 模型消耗沙盒（回放 dump 输入 + GPU 计时 + 尺寸/k 扫描）
    add_executable(mgpu_xefg_bench xefg_bench_win.cpp)
    target_link_libraries(mgpu_xefg_bench PRIVATE mgpu_win_fg d3d12 dxgi)
    target_include_directories(mgpu_xefg_bench PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/xess/inc)

    # ★ 2026-12-19：离线解码 consumer 侧 dump 数据集（fr 码流 -> RAW 数据集）
    add_executable(fr_decode_dataset fr_decode_dataset_win.cpp
        ${CMAKE_SOURCE_DIR}/src/fg/shader_cso_win.cpp)
    target_link_libraries(fr_decode_dataset PRIVATE d3d12 dxgi d3dcompiler)
    target_include_directories(fr_decode_dataset PRIVATE ${CMAKE_SOURCE_DIR}/include)
endif()
