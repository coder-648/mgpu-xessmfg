cmake_minimum_required(VERSION 3.16)
project(mgpu_xessmfg LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if (MSVC)
    add_compile_options(/W4 /permissive- /utf-8)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
else()
    add_compile_options(-Wall -Wextra -Wpedantic)
endif()

# ---- mgpu_core: 平台无关的纯控制核（限帧/门控/决策/时态机）--------------
add_library(mgpu_core STATIC
    src/fsm.cpp
    src/frame_ring.cpp
)
target_include_directories(mgpu_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/mgpu_shared)

find_package(Threads REQUIRED)
target_link_libraries(mgpu_core PUBLIC Threads::Threads)

# vendored 外部依赖（头文件接口，供后续 Windows 目标消费；不编译）
add_subdirectory(third_party)

# ---- Windows 专属后端（自有实现；只在 Windows 编译）----------------------
if (WIN32)
    # P1-1 传输选择（12.6 方案 A）：默认走 xm v1 + DfSync + 独立 xess_mfg_producer.dll；
    # 下面的 MvDepthRing 路径仅作回退开关，G1 通过后删除。
    option(MGPU_LEGACY_MVRING "Track B legacy MvDepthRing path (fallback only, retired after G1)" OFF)
    if (MGPU_LEGACY_MVRING)
        add_compile_definitions(MGPU_LEGACY_MVRING=1)
    else()
        add_compile_definitions(MGPU_LEGACY_MVRING=0)
    endif()

    # MinHook（vendored）：NGX 前置 + Streamline 架构伪装
    enable_language(C)
    add_library(mgpu_minhook STATIC
        third_party/minhook/src/buffer.c
        third_party/minhook/src/trampoline.c
        third_party/minhook/src/hook.c
        third_party/minhook/src/hde/hde32.c
        third_party/minhook/src/hde/hde64.c)
    target_include_directories(mgpu_minhook PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/minhook/include
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/minhook/src)

    # ---- 构建期 CSO（P3-1/P3-3，KICKOFF 约束 5）----------------------------
    # 颜色/HUDless/码流/marker 的 HLSL 在构建期编译成 .cso；发布运行时不 D3DCompile。
    # 没有 dxc/fxc 的机器只拷贝 .hlsl（仅当 MGPU_DEV_D3DCOMPILE=1 时运行期回退）。
    set(MGPU_SHADER_DIR ${CMAKE_CURRENT_SOURCE_DIR}/shaders)
    set(MGPU_CSO_OUT ${CMAKE_BINARY_DIR}/shaders)
    file(MAKE_DIRECTORY ${MGPU_CSO_OUT})
    find_program(MGPU_DXC NAMES dxc)
    find_program(MGPU_FXC NAMES fxc)
    set(MGPU_SHADER_NAMES colour_convert hudless_reconstruct codec_encode codec_decode xm_marker ui_synth mv_depth_upscale)
    set(MGPU_CSO_FILES "")
    foreach(sh ${MGPU_SHADER_NAMES})
        if (MGPU_DXC)
            add_custom_command(OUTPUT ${MGPU_CSO_OUT}/${sh}.cso
                COMMAND ${MGPU_DXC} -T cs_6_0 -E main -Fo ${MGPU_CSO_OUT}/${sh}.cso
                        ${MGPU_SHADER_DIR}/${sh}.hlsl
                DEPENDS ${MGPU_SHADER_DIR}/${sh}.hlsl
                COMMENT "dxc ${sh}.hlsl")
            list(APPEND MGPU_CSO_FILES ${MGPU_CSO_OUT}/${sh}.cso)
        elseif (MGPU_FXC)
            add_custom_command(OUTPUT ${MGPU_CSO_OUT}/${sh}.cso
                COMMAND ${MGPU_FXC} /nologo /T cs_5_0 /E main
                        /Fo ${MGPU_CSO_OUT}/${sh}.cso ${MGPU_SHADER_DIR}/${sh}.hlsl
                DEPENDS ${MGPU_SHADER_DIR}/${sh}.hlsl
                COMMENT "fxc ${sh}.hlsl")
            list(APPEND MGPU_CSO_FILES ${MGPU_CSO_OUT}/${sh}.cso)
        endif()
    endforeach()
    add_custom_target(mgpu_shaders ALL DEPENDS ${MGPU_CSO_FILES})
    foreach(sh ${MGPU_SHADER_NAMES})
        add_custom_command(TARGET mgpu_shaders POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    ${MGPU_SHADER_DIR}/${sh}.hlsl ${MGPU_CSO_OUT}/${sh}.hlsl)
    endforeach()
    message(STATUS "mgpu: cso compiler = ${MGPU_DXC}${MGPU_FXC} (empty = dev-compile only)")

    add_library(mgpu_win_transport STATIC src/transport/wgc_capture_win.cpp)
    target_link_libraries(mgpu_win_transport PUBLIC mgpu_core)
    # C++/WinRT(WGC) + D3D11 + WinRT 激活
    target_link_libraries(mgpu_win_transport PRIVATE d3d11 dxgi windowsapp runtimeobject)

    add_library(mgpu_win_fg STATIC
        src/fg/xess_fg_backend_win.cpp
        src/fg/xefg_pacing_win.cpp
        src/fg/amd_flip_meter_win.cpp
        src/fg/antilag2_meter_win.cpp)
    target_link_libraries(mgpu_win_fg PUBLIC mgpu_core)
    target_include_directories(mgpu_win_fg PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/xess/inc)
    target_link_libraries(mgpu_win_fg PRIVATE d3d12 dxgi bcrypt)

    # 旧 MvDepthRing 发布器（回退路径专用；方案 A 下不建库）
    if (MGPU_LEGACY_MVRING)
        add_library(mgpu_win_mvring STATIC src/transport/mv_ring_win.cpp)
        target_link_libraries(mgpu_win_mvring PUBLIC mgpu_core)
        target_link_libraries(mgpu_win_mvring PRIVATE d3d12 dxgi)
    endif ()

    # 注入/记录层（自有实现）：P1-6 起整体作为库链进 fakerFG，不再逐个源复制
    add_library(mgpu_win_shim STATIC
        src/shim/proxy_swapchain_win.cpp
        src/shim/ngx_parameter_win.cpp
        src/shim/dlssg_provider_win.cpp
        src/shim/marker_stamper_win.cpp
        src/shim/producer_sink_win.cpp      # 方案 A 下为空 TU（回退开关见文件头）
        src/shim/sl_capture_win.cpp
        src/shim/sl_proxy_win.cpp
        src/shim/ngx_exports_win.cpp)   # P8：DLSSG_* 别名/参数填充/Get* 查询
    target_link_libraries(mgpu_win_shim PUBLIC mgpu_core)
    target_include_directories(mgpu_win_shim PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/dlss/include
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/streamline/include)
    target_link_libraries(mgpu_win_shim PRIVATE d3d11 d3d12 dxgi)
    if (MGPU_LEGACY_MVRING)
        target_link_libraries(mgpu_win_shim PRIVATE mgpu_win_mvring)
    endif ()

    # NGX 前置 / Streamline 架构伪装（P1-6：以前没有任何目标编译它们）
    add_library(mgpu_win_ngxfront STATIC
        src/producer/ngx_front_win.cpp
        src/producer/sl_arch_win.cpp)
    target_link_libraries(mgpu_win_ngxfront PUBLIC mgpu_core mgpu_minhook)
    target_include_directories(mgpu_win_ngxfront PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/dlss/include
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/streamline/include)
    target_link_libraries(mgpu_win_ngxfront PRIVATE d3d12 dxgi psapi)
    if (MGPU_LEGACY_MVRING)
        # 旧 host 直接发布 MV/depth 到 MvDepthRing，只在回退路径存在
        target_sources(mgpu_win_ngxfront PRIVATE src/producer/ngx_host_win.cpp)
        target_link_libraries(mgpu_win_ngxfront PRIVATE mgpu_win_mvring)
    endif ()

    # consumer.exe（显示侧主程序；P1-4：只用 XmConsumer，不再链旧环/DF 适配器）
    add_executable(mgpu_consumer
        src/runtime/consumer_main_win.cpp
        src/transport/wgc_capture_win.cpp
        src/transport/xm_consumer_win.cpp
        src/fg/xess_fg_backend_win.cpp
        src/fg/xefg_pacing_win.cpp
        src/fg/shader_cso_win.cpp)
    add_dependencies(mgpu_consumer mgpu_shaders)
    target_link_libraries(mgpu_consumer PRIVATE mgpu_core)
    target_include_directories(mgpu_consumer PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/xess/inc)
    target_link_libraries(mgpu_consumer PRIVATE d3d11 d3d12 d3dcompiler dxgi windowsapp runtimeobject psapi user32 gdi32 ole32 dwmapi shcore winmm)

    # consumer v3（27_CONSUMER_V3）：**单线程** + 自持交换链 + VRR 窗口
    #   v2（三线程 + XeFG 代建交换链）已废止，见 docs/rewrite/27_CONSUMER_V3.md §27.1
    add_executable(mgpu_consumer_v3
        src/runtime/consumer_v3_win.cpp
        src/transport/wgc_capture_win.cpp
        src/transport/xm_consumer_win.cpp
        src/fg/xess_fg_backend_win.cpp
        src/fg/xefg_pacing_win.cpp
        src/fg/shader_cso_win.cpp)
    add_dependencies(mgpu_consumer_v3 mgpu_shaders)
    target_link_libraries(mgpu_consumer_v3 PRIVATE mgpu_core)
    target_include_directories(mgpu_consumer_v3 PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/xess/inc)
    target_link_libraries(mgpu_consumer_v3 PRIVATE d3d11 d3d12 d3dcompiler dxgi windowsapp runtimeobject psapi user32 gdi32 ole32 dwmapi shcore winmm dcomp)

    # §27.5.9 独立 VRR 探针（只有窗口 + 呈现，不含 XeFG/抓取）：
    #   "窗口层能否支持 VRR" 的前置验证工具。见 docs/rewrite/27_CONSUMER_V3.md
    add_executable(mgpu_vrr_probe src/runtime/vrr_probe_win.cpp)
    target_link_libraries(mgpu_vrr_probe PRIVATE d3d12 dxgi user32 gdi32 winmm)

    # 块 28（P0）：**VRR 宿主** —— 窗口 + 自建链 + 合成测试图 + 判定 + 遥测。
    #   与探针的区别：它有 host 契约（VrrPolicy/模式切换/遥测/JSONL），是采集与 FG
    #   将来的容器（28_VRR_HOST §28.5/§28.11）。不含抓取、不含 XeFG、不含双卡。
    #   P1（MGPU_HOST_SOURCE=game）复用 WGC + 颜色桥，所以还要链 capture/shader。
    #   MGPU_BUILD_VRR_HOST=OFF 可单独关掉（例如只想验证 v3 时避免它阻塞整条构建）。
    option(MGPU_BUILD_VRR_HOST "Build the P0 VRR host (28_VRR_HOST)" ON)
    if (MGPU_BUILD_VRR_HOST)
        add_executable(mgpu_vrr_host
            src/runtime/vrr_host_win.cpp
            src/transport/wgc_capture_win.cpp      # P1：抓游戏窗口
            src/transport/xm_consumer_win.cpp      # P2b：真 MV/Depth（xm 环）
            src/fg/shader_cso_win.cpp)             # P1：颜色桥的 colour_convert CSO
        add_dependencies(mgpu_vrr_host mgpu_shaders)
        target_link_libraries(mgpu_vrr_host PRIVATE mgpu_core)
        target_include_directories(mgpu_vrr_host PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/include
            ${CMAKE_CURRENT_SOURCE_DIR}/third_party/xess/inc)   # P2：XeFG 后端
        target_link_libraries(mgpu_vrr_host PRIVATE
            mgpu_win_fg                                        # P2：XessFgBackend
            d3d11 d3d12 d3dcompiler dxgi windowsapp runtimeobject psapi
            user32 gdi32 dwmapi winmm bcrypt)
    endif()

    # producer v1（协议 v1，自有代码；部署名 xess_mfg_producer.dll，供 fakerFG 加载）
    add_library(mgpu_producer SHARED
        src/transport/xm_producer_win.cpp
        src/transport/xm_marker_win.cpp
        src/fg/shader_cso_win.cpp)
    add_dependencies(mgpu_producer mgpu_shaders)
    target_link_libraries(mgpu_producer PRIVATE mgpu_core)
    target_link_libraries(mgpu_producer PRIVATE d3d12 d3dcompiler dxgi)
    set_target_properties(mgpu_producer PROPERTIES OUTPUT_NAME xess_mfg_producer PREFIX "")

    # producer fakerFG.dll（游戏侧：DXGI 转发 + NVSDK 导出 + fg api + producer 加载器）
    add_library(mgpu_fakerfg SHARED
        src/runtime/producer_dll_win.cpp
        src/runtime/producer_runtime_win.cpp
        src/runtime/producer_loader_win.cpp
        src/runtime/fg_api_win.cpp
        src/runtime/ngx_host_bridge_win.cpp
        src/runtime/dxgi_hook_win.cpp)
    target_link_libraries(mgpu_fakerfg PUBLIC mgpu_core mgpu_win_shim mgpu_win_ngxfront mgpu_win_fg)
    # fakerFG 是“垫片”：NVSDK_NGX_*/SL 代理都在静态库里，静态库成员若没被引用会被丢弃，
    # 必须整库链接，否则 DLL 里没有 NVSDK_NGX_* 导出（游戏看不到 DLSS-G）。
    if (MSVC)
        target_link_options(mgpu_fakerfg PRIVATE
            "/WHOLEARCHIVE:$<TARGET_FILE_NAME:mgpu_win_shim>"
            "/WHOLEARCHIVE:$<TARGET_FILE_NAME:mgpu_win_ngxfront>")
    endif()
    target_include_directories(mgpu_fakerfg PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/dlss/include)
    target_link_libraries(mgpu_fakerfg PRIVATE d3d11 d3d12 dxgi)
    if (MGPU_LEGACY_MVRING)
        target_link_libraries(mgpu_fakerfg PRIVATE mgpu_win_mvring)
    endif ()
    set_target_properties(mgpu_fakerfg PROPERTIES OUTPUT_NAME fakerFG PREFIX "")
endif()

# ---- 测试 -------------------------------------------------------------
enable_testing()
add_subdirectory(tests)

# ---- 工具（跨平台冒烟）------------------------------------------------
option(MGPU_BUILD_TOOLS "Build cross-platform smoke tools" ON)
if (MGPU_BUILD_TOOLS)
    add_subdirectory(tools)
endif()
