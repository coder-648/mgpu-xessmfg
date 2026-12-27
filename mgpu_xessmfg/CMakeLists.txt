cmake_minimum_required(VERSION 3.16)
project(mgpu_xessmfg LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if (MSVC)
    add_compile_options(/W4 /permissive- /utf-8)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
    # 2026-12-25 (Wuchang startup AV): MSVC 14.44 makes std::mutex / std::condition_variable
    # constexpr-constructed (zero-init, relying on the 14.4x msvcp140 embedded-SRWLOCK impl).
    # Games that ship an older msvcp140.dll next to the exe (Wuchang does) crash in the first
    # lock: the old _Mtx_lock dereferences the +8 slot as a pointer (AV reading 0x0).
    # Define the STL compat switch so mutex/cv fall back to runtime init
    # (_Mtx_init_in_situ / _Cnd_init_in_situ -- exported by both old and new msvcp140).
    add_compile_definitions(_DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR)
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

    # ---- mfg_pacing：MFG-Unlocker 上游 pacing 层**原样编入**（路线 A §3-D1 / M0）----
    #   只加"胶水" mfg_compat_win.cpp 实现上游缺的 5 个链接符号；sdk_pacing.cpp 一字不改，
    #   升级 = rsync third_party/MFG-Unlocker-main + 重编 + 回归（见 docs/design/
    #   ROUTE_A_MFG_NATIVE_COMPAT_PLAN.md §6）。M0 只做"能编、能链、测试仍绿"：
    #   真正 Install/Register 是 M2。
    option(MGPU_MFG_PACING "Link the MFG-Unlocker upstream pacing layer (route A)" ON)
    set(MGPU_MFG_NATIVE_ROOT "" CACHE PATH
        "MFG-Unlocker 'source/native' tree (route A upstream; empty = auto-detect)")
    set(MGPU_HAVE_MFG_PACING FALSE)
    if (MGPU_MFG_PACING)
        if (NOT MGPU_MFG_NATIVE_ROOT)
            foreach(candidate
                    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/MFG-Unlocker-main/source/native
                    ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/MFG-Unlocker-main/source/native)
                if (EXISTS ${candidate}/xess/sdk_pacing.cpp)
                    set(MGPU_MFG_NATIVE_ROOT ${candidate})
                    break()
                endif()
            endforeach()
        endif()
        if (MGPU_MFG_NATIVE_ROOT AND EXISTS ${MGPU_MFG_NATIVE_ROOT}/xess/sdk_pacing.cpp)
            set(MGPU_HAVE_MFG_PACING TRUE)
            add_library(mfg_pacing STATIC
                ${MGPU_MFG_NATIVE_ROOT}/xess/sdk_pacing.cpp   # ← 上游源码，不改一行
                src/fg/mfg_compat_win.cpp)                    # ← 我们的 5 个符号 + 门面
            # 上游 xess_mod.h 用 std::span（<span> 在 MSVC 的 C++17 模式下是硬错误）。
            set_target_properties(mfg_pacing PROPERTIES
                CXX_STANDARD 20
                CXX_STANDARD_REQUIRED ON)
            # ★ 必须是 NOMINMAX：`sdk_pacing.h` 先包含 <windows.h>（无 NOMINMAX），
            #   windows.h 的 min/max 函数式宏会吃掉 `latency_pacing.h` 里
            #   `std::min({a,b,c})` 的 3 个参数（C4002）→ 花括号失配（C1075）→ 全文件崩。
            #   上游自己的 source/native/CMakeLists.txt 也是 NOMINMAX + WIN32_LEAN_AND_MEAN。
            target_compile_definitions(mfg_pacing PRIVATE NOMINMAX)
            target_include_directories(mfg_pacing PRIVATE
                ${MGPU_MFG_NATIVE_ROOT}                       # overlay_native.h / port/… / vulkan/…
                ${MGPU_MFG_NATIVE_ROOT}/xess                  # sdk_pacing.h / xess_policy.h / xess_mod.h
                # 上游 port_support.h 用**裸名**包含 <xefg_swapchain_d3d12.h> / <xell_d3d12.h>，
                # 而我们的 Intel 头在 inc/xess_fg/ 与 inc/xell/ 下（其余代码用 <xess_fg/…>）。
                ${CMAKE_CURRENT_SOURCE_DIR}/third_party/xess/inc
                ${CMAKE_CURRENT_SOURCE_DIR}/third_party/xess/inc/xess_fg
                ${CMAKE_CURRENT_SOURCE_DIR}/third_party/xess/inc/xell)
            # third_party/minhook 的 MinHook.h 只差注释，结构布局与上游逐字一致 → 直接复用 mgpu_minhook。
            target_link_libraries(mfg_pacing PUBLIC mgpu_core)
            target_link_libraries(mfg_pacing PRIVATE mgpu_minhook d3d12 dxgi bcrypt)
            message(STATUS "mgpu: mfg_pacing (route A) <- ${MGPU_MFG_NATIVE_ROOT}")

            # M0 的链接验收目标（不部署、不跑逻辑）：取上游 + 适配层每个入口的地址。
            add_executable(mgpu_mfg_pacing_check src/fg/mfg_pacing_check_win.cpp)
            # 本目标直接 include 上游 xess_mod.h（<span>），同样需要 C++20。
            set_target_properties(mgpu_mfg_pacing_check PROPERTIES
                CXX_STANDARD 20
                CXX_STANDARD_REQUIRED ON)
            target_compile_definitions(mgpu_mfg_pacing_check PRIVATE NOMINMAX)
            target_include_directories(mgpu_mfg_pacing_check PRIVATE
                ${MGPU_MFG_NATIVE_ROOT}
                ${MGPU_MFG_NATIVE_ROOT}/xess)
            target_link_libraries(mgpu_mfg_pacing_check PRIVATE mfg_pacing)
        else()
            message(WARNING
                "mgpu: MGPU_MFG_PACING=ON 但找不到 MFG-Unlocker 的 source/native "
                "（已试 third_party/MFG-Unlocker-main 与 ../third_party/MFG-Unlocker-main）；"
                "路线 A 的上游 pacing 层本次不编译，宿主回落自研 flip queue（MGPU_XEFG_PACING=self）。"
                "可用 -DMGPU_MFG_NATIVE_ROOT=<path> 指定。")
        endif()
    endif()

    # ---- 构建期 CSO（P3-1/P3-3，KICKOFF 约束 5）----------------------------
    # 颜色/HUDless/码流/marker 的 HLSL 在构建期编译成 .cso；发布运行时不 D3DCompile。
    # 没有 dxc/fxc 的机器只拷贝 .hlsl（仅当 MGPU_DEV_D3DCOMPILE=1 时运行期回退）。
    set(MGPU_SHADER_DIR ${CMAKE_CURRENT_SOURCE_DIR}/shaders)
    set(MGPU_CSO_OUT ${CMAKE_BINARY_DIR}/shaders)
    file(MAKE_DIRECTORY ${MGPU_CSO_OUT})
    find_program(MGPU_DXC NAMES dxc)
    find_program(MGPU_FXC NAMES fxc)
    set(MGPU_SHADER_NAMES colour_convert hudless_reconstruct codec_encode codec_decode xm_marker ui_synth mv_depth_upscale
        depth_to_r32 mv_to_rg16 mv4_to_rg16
        hudless_to_pq hudless_lut_build hudless_lut_fill hudless_patch_apply hudless_final
        codec_encode_ui_sparse
        codec_encode_mv codec_encode_depth codec_encode_ui
        codec_decode_mv codec_decode_depth codec_decode_ui)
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
    # ★ X2：D3D11 compute 变体必须用 fxc cs_5_0（dxc cs_6_0 无法被 D3D11 加载）
    if (MGPU_FXC)
        add_custom_command(OUTPUT ${MGPU_CSO_OUT}/colour_convert_d11_vs.cso
            COMMAND ${MGPU_FXC} /nologo /T vs_5_0 /E main_vs
                    /Fo ${MGPU_CSO_OUT}/colour_convert_d11_vs.cso ${MGPU_SHADER_DIR}/colour_convert_d11.hlsl
            DEPENDS ${MGPU_SHADER_DIR}/colour_convert_d11.hlsl
            COMMENT "fxc colour_convert_d11.hlsl vs_5_0")
        add_custom_command(OUTPUT ${MGPU_CSO_OUT}/colour_convert_d11_ps.cso
            COMMAND ${MGPU_FXC} /nologo /T ps_5_0 /E main_ps
                    /Fo ${MGPU_CSO_OUT}/colour_convert_d11_ps.cso ${MGPU_SHADER_DIR}/colour_convert_d11.hlsl
            DEPENDS ${MGPU_SHADER_DIR}/colour_convert_d11.hlsl
            COMMENT "fxc colour_convert_d11.hlsl ps_5_0")
        list(APPEND MGPU_CSO_FILES ${MGPU_CSO_OUT}/colour_convert_d11_vs.cso ${MGPU_CSO_OUT}/colour_convert_d11_ps.cso)
    endif()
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

    # 2026-12-16: P0 bench tool — controllable synthetic window + WGC content oracle
    add_executable(mgpu_wgc_stress tools/bench_wgc_stress_win.cpp)
    target_link_libraries(mgpu_wgc_stress PRIVATE mgpu_win_transport d3d11 dxgi d3dcompiler winmm windowsapp runtimeobject user32 gdi32)
    target_include_directories(mgpu_wgc_stress PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)

    add_library(mgpu_win_fg STATIC
        src/fg/xess_fg_backend_win.cpp
        src/fg/xefg_pacing_win.cpp
        src/fg/flip_queue_win.cpp
        src/fg/flip_meter_win.cpp          # ★ flip meter 选择器（软件级/驱动级分模块，2026-12-08）
        src/fg/flip_meter_sw_win.cpp       # ★ 软件级：FSR3 式 presenter（纯 CPU，无驱动依赖）
        src/fg/flip_meter_os_win.cpp       # ★ OptiScaler 式（绝对网格 + 闭环跟随）
        src/fg/amd_flip_meter_win.cpp
        src/fg/antilag2_meter_win.cpp
        src/fg/xefg_internal_win.cpp      # ★ XeFG 内部 API（Execute）绑定：自持呈现的地基，2026-12-11
        src/fg/mfg_pacing_host_win.cpp)   # 路线 A/M2：上游 sdk_pacing 门面（无上游树时全空操作）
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
        src/shim/ngx_exports_win.cpp    # P8：DLSSG_* 别名/参数填充/Get* 查询
        src/fg/shader_cso_win.cpp)      # HUDless 快照的 scRGB->PQ CSO（sl_proxy 用）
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
        src/producer/sl_arch_win.cpp
        src/producer/reflex_hook_win.cpp)   # ★ Step 0：Reflex/NVAPI 低延迟观测（docs/rewrite/70）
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
        src/transport/fg_link_win.cpp       # ★ 2026-12-23（76）：XmConsumer epoch/FgLink
        src/transport/fg_bus_win.cpp
        src/runtime/fg_peer_win.cpp
        src/runtime/fg_producer_sup_win.cpp
        src/runtime/fg_supervisor_win.cpp
        src/runtime/fg_worker_win.cpp
        src/transport/xm_consumer_win.cpp
        src/transport/xm_consumer_transport_win.cpp   # 消费者传输：解码/raw 拷贝（按 lane）
        src/fg/xess_fg_backend_win.cpp
        src/fg/xefg_pacing_win.cpp
        src/fg/flip_queue_win.cpp          # flip queue（GPU 侧闸门，xefg_pacing 的 Detour 依赖它）
        src/fg/flip_meter_win.cpp          # ★ flip meter 选择器（分模块：软件级 / 驱动级）
        src/fg/flip_meter_sw_win.cpp       # ★ 软件级：FSR3 式 presenter
        src/fg/flip_meter_os_win.cpp       # ★ OptiScaler 式（绝对网格 + 闭环跟随）
        src/fg/mfg_pacing_host_win.cpp      # 路线 A/M2：上游 sdk_pacing 门面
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
        src/transport/fg_link_win.cpp       # ★ 2026-12-23（76）：XmConsumer epoch/FgLink
        src/transport/fg_bus_win.cpp
        src/runtime/fg_peer_win.cpp
        src/runtime/fg_producer_sup_win.cpp
        src/runtime/fg_supervisor_win.cpp
        src/runtime/fg_worker_win.cpp
        src/transport/xm_consumer_win.cpp
        src/transport/xm_consumer_transport_win.cpp   # 消费者传输：解码/raw 拷贝（按 lane）
        src/fg/xess_fg_backend_win.cpp
        src/fg/xefg_pacing_win.cpp
        src/fg/flip_queue_win.cpp          # flip queue（同上；v3 也直接编译 fg 源，不链 mgpu_win_fg）
        src/fg/flip_meter_win.cpp          # ★ flip meter 选择器（分模块：软件级 / 驱动级）
        src/fg/flip_meter_sw_win.cpp       # ★ 软件级：FSR3 式 presenter
        src/fg/flip_meter_os_win.cpp       # ★ OptiScaler 式（绝对网格 + 闭环跟随）
        src/fg/mfg_pacing_host_win.cpp      # 路线 A/M2：上游 sdk_pacing 门面
        src/transport/xm_consumer_transport_win.cpp   # 消费者传输：解码/raw 拷贝（按 lane）
        src/fg/shader_cso_win.cpp)
    add_dependencies(mgpu_consumer_v3 mgpu_shaders)
    target_link_libraries(mgpu_consumer_v3 PRIVATE mgpu_core)
    target_include_directories(mgpu_consumer_v3 PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/xess/inc)
    target_link_libraries(mgpu_consumer_v3 PRIVATE d3d11 d3d12 d3dcompiler dxgi windowsapp runtimeobject psapi user32 gdi32 ole32 dwmapi shcore winmm dcomp)

    # §27.5.9 独立 VRR 探针（只有窗口 + 呈现，不含 XeFG/抓取）：
    #   "窗口层能否支持 VRR" 的前置验证工具。见 docs/rewrite/27_CONSUMER_V3.md
    add_executable(mgpu_vrr_probe src/runtime/vrr_probe_win.cpp)
    target_link_libraries(mgpu_vrr_probe PRIVATE d3d12 dxgi user32 gdi32 winmm)

    # V20：GPU 帧忙时探针验证工具（vtable 钩 ExecuteCommandLists + 前后 timestamp-only list）
    add_executable(mgpu_gpu_busy_probe tools/gpu_busy_probe_win.cpp)
    target_link_libraries(mgpu_gpu_busy_probe PRIVATE d3d12 dxgi user32)

    # ---- v4 消费端（docs/rewrite/37 §2 / 40 §10）--------------------------------
    #   一个静态库装**全部 host 模块**（上下文 + 五段 + 初始化 + pacer），
    #   两个入口 exe 只差 HostProfile（见 include/mgpu/runtime/host_ctx.h）：
    #     mgpu_consumer_v4.exe  = **v4**：H=C / sync=1 / 名义 vblank 锁相 / vsync 带 k 环 /
    #                             present+worker 拆线程（不依赖 VRR，面板开不开 FreeSync 一致）
    #     mgpu_vrr_host.exe     = legacy：把上面几项在"用户没显式设"时关掉 → 复现 96e，做 A/B 基线
    #   MGPU_BUILD_VRR_HOST=OFF 可单独关掉两个 exe（例如只想验证 v3 时避免它阻塞整条构建）。
    option(MGPU_BUILD_VRR_HOST "Build the v4 consumer + legacy vrr host" ON)
    if (MGPU_BUILD_VRR_HOST)
        add_library(mgpu_win_host STATIC
            src/runtime/host_util_win.cpp       # 时基/env/窗口过程/输入转发/速率/DWM
            src/runtime/host_common_win.cpp     # 会话心跳/提交/barrier/ack/tag/抓取/诊断
            src/runtime/host_colour_stream_win.cpp  # ★ 2026-12-18：颜色来源实现二（stream packet）
            src/runtime/host_dataset_dump_win.cpp  # ★ 2026-12-19：consumer 侧数据集 dump
            src/runtime/host_colour_wgc_win.cpp     # ★ 2026-12-18：颜色来源实现一（WGC 抓窗，独立）
            src/runtime/host_colour_source_win.cpp  # ★ 2026-12-18：颜色来源工厂（IColourSource）
            src/runtime/host_pacer_win.cpp      # V1：名义 vblank 锁相 pacer
            src/runtime/host_pacing_win.cpp     # stage_pacing（控制面：FSM/gear/band/pace）
            src/runtime/host_pipeline_win.cpp   # stage_capture + stage_prepare + worker_loop
            src/runtime/host_present_win.cpp    # stage_present（呈现面）
            src/runtime/host_window_win.cpp     # stage_window（遥测面）
            src/runtime/host_init_win.cpp       # host_init_* + host_shutdown
            src/runtime/own_presenter_win.cpp
            src/runtime/gpu_busy_dxgk_win.cpp      # ★★ 2026-12-27 DXGK 每进程真实 GPU 忙时（消费者自身成本）
            src/runtime/host_of_fallback_win.cpp   # v2 miss 降级：FFX OF + 深度引导   # ★ S2 自持呈现（内部 Execute）自检/骨架，2026-12-11
            src/runtime/host_run_win.cpp        # host_run()（策略 + 循环骨架 + 收尾）
            src/transport/wgc_capture_win.cpp   # P1：抓游戏窗口
            src/transport/fg_link_win.cpp       # ★ 2026-12-23（76）：FgLink（worker/supervisor 握手）
            src/transport/fg_bus_win.cpp
            src/runtime/fg_peer_win.cpp
            src/runtime/fg_producer_sup_win.cpp
            src/runtime/fg_supervisor_win.cpp
            src/runtime/fg_worker_win.cpp
            src/transport/xm_consumer_win.cpp   # P2b：真 MV/Depth（xm 环）
            src/transport/xm_consumer_transport_win.cpp   # 传输实现：解码/raw 拷贝（按 lane）
            src/fg/shader_cso_win.cpp)          # P1：颜色桥的 colour_convert CSO
        add_dependencies(mgpu_win_host mgpu_shaders)
        target_link_libraries(mgpu_win_host PUBLIC mgpu_core mgpu_win_fg)   # P2：XessFgBackend
        target_include_directories(mgpu_win_host PUBLIC
            ${CMAKE_CURRENT_SOURCE_DIR}/include
            ${CMAKE_CURRENT_SOURCE_DIR}/third_party/xess/inc
            ${CMAKE_CURRENT_SOURCE_DIR}/third_party/ffx/include)
        target_link_libraries(mgpu_win_host PRIVATE
            d3d11 d3d12 d3dcompiler dxgi windowsapp runtimeobject psapi
            user32 gdi32 dwmapi winmm bcrypt
            ${CMAKE_CURRENT_SOURCE_DIR}/third_party/ffx/lib/ffx_opticalflow_x64.lib
            ${CMAKE_CURRENT_SOURCE_DIR}/third_party/ffx/lib/ffx_backend_dx12_x64.lib)

        add_executable(mgpu_consumer_v4 src/runtime/consumer_v4_win.cpp)
        target_link_libraries(mgpu_consumer_v4 PRIVATE mgpu_win_host)

        add_executable(mgpu_vrr_host src/runtime/vrr_host_win.cpp)
        target_link_libraries(mgpu_vrr_host PRIVATE mgpu_win_host)

        # ★ 2026-12-23（76）：ConsumerSupervisor —— 独立常驻程序（控制台 UI；管理 worker）
        add_executable(mgpu_console
            src/runtime/mgpu_console_win.cpp
            src/transport/fg_link_win.cpp
            src/transport/fg_bus_win.cpp
            src/runtime/fg_peer_win.cpp
            src/runtime/fg_producer_sup_win.cpp
            src/runtime/fg_supervisor_win.cpp
            src/runtime/fg_worker_win.cpp)
        target_include_directories(mgpu_console PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    endif()

    # producer v1（协议 v1，自有代码；部署名 xess_mfg_producer.dll，供 fakerFG 加载）
    add_library(mgpu_producer SHARED
        src/transport/xm_producer_win.cpp
        src/transport/xm_marker_win.cpp
        src/transport/xm_producer_state_win.cpp
        src/transport/xm_tx_layout_win.cpp
        src/transport/xm_prod_util_win.cpp
        src/transport/xm_tx_encode_win.cpp
        src/transport/xm_record_win.cpp
        src/transport/xm_present_publish_win.cpp
        src/transport/xm_producer_lifecycle_win.cpp
        src/transport/xm_present_streams_win.cpp
        src/transport/xm_tx_diag_win.cpp
        src/transport/xm_tx_stage_win.cpp
        src/transport/xm_tx_apply_win.cpp
        src/transport/xm_tx_codec_win.cpp
        src/transport/xm_tx_texture_win.cpp
        src/transport/xm_tx_colour_win.cpp   # ★ 2026-12-16：颜色流传输协议（wgc / stream）
        src/transport/xm_dataset_dump_win.cpp  # ★ 2026-12-19：真机数据集 dump
        src/transport/xm_tx_resample_win.cpp
        src/transport/fg_link_win.cpp        # ★ 2026-12-23（76）：FgLink / epoch 握手
        src/transport/fg_bus_win.cpp
        src/runtime/fg_peer_win.cpp
        src/runtime/fg_producer_sup_win.cpp
        src/runtime/fg_supervisor_win.cpp
        src/runtime/fg_worker_win.cpp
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
        src/runtime/dxgi_hook_win.cpp
        src/runtime/fg_governor_win.cpp        # ★ 2026-12-23（76）：FgGovernor（游戏态权威）
        src/transport/fg_link_win.cpp          # ★ 2026-12-23（76）：FgLink
        src/transport/fg_bus_win.cpp
        src/runtime/fg_peer_win.cpp
        src/runtime/fg_producer_sup_win.cpp
        src/runtime/fg_supervisor_win.cpp
        src/runtime/fg_worker_win.cpp
        src/runtime/gpu_frame_probe_win.cpp   # ★ V21 GPU 帧忙时探针（仅观测）
        src/runtime/gpu_busy_dxgk_win.cpp)    # ★★ 2026-12-27 DXGK 每进程真实 GPU 忙时（引擎无关）
    target_link_libraries(mgpu_fakerfg PUBLIC mgpu_core mgpu_win_shim mgpu_win_ngxfront mgpu_win_fg)
    # fakerFG 是“垫片”：NVSDK_NGX_*/SL 代理都在静态库里，静态库成员若没被引用会被丢弃，
    # 必须整库链接，否则 DLL 里没有 NVSDK_NGX_* 导出（游戏看不到 DLSS-G）。
    if (MSVC)
        target_link_options(mgpu_fakerfg PRIVATE
            "/WHOLEARCHIVE:$<TARGET_FILE_NAME:mgpu_win_shim>"
            "/WHOLEARCHIVE:$<TARGET_FILE_NAME:mgpu_win_ngxfront>")
    endif()
    target_include_directories(mgpu_fakerfg PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/dlss/include)
    # d3dcompiler：HUDless 快照的 dev-compile 兜底（发布走 CSO，但符号仍要解析）
    target_link_libraries(mgpu_fakerfg PRIVATE d3d11 d3d12 d3dcompiler dxgi)
    if (MGPU_LEGACY_MVRING)
        target_link_libraries(mgpu_fakerfg PRIVATE mgpu_win_mvring)
    endif ()
    set_target_properties(mgpu_fakerfg PROPERTIES OUTPUT_NAME fakerFG PREFIX "")

    # ---- 路线 A（M0/M2）：上游 pacing 层接进宿主 ----
    #   M0 只是把库放进链接行（符号解析由 mgpu_mfg_pacing_check 证明）；
    #   M2 起 `mfg_pacing_host_win.cpp` 真的转发 Install/Register/SetFlipQueue。
    #   没有上游树时 MGPU_HAVE_MFG_PACING 未定义 → 门面编译成空操作，行为回到 M1。
    if (MGPU_HAVE_MFG_PACING)
        foreach(target mgpu_consumer mgpu_consumer_v3 mgpu_win_fg mgpu_win_host)
            target_compile_definitions(${target} PRIVATE MGPU_HAVE_MFG_PACING=1)
            # 只有 mfg_pacing_host_win.cpp 需要 sdk_pacing.h
            target_include_directories(${target} PRIVATE ${MGPU_MFG_NATIVE_ROOT}/xess)
        endforeach()
        # mgpu_win_fg 里的后端要调门面 → 让它自己把 mfg_pacing 传下去（fakerFG 也走它）
        target_link_libraries(mgpu_win_fg PUBLIC mfg_pacing)
        foreach(target mgpu_consumer mgpu_consumer_v3)
            target_link_libraries(${target} PRIVATE mfg_pacing)
        endforeach()
        if (TARGET mgpu_win_host)
            target_link_libraries(mgpu_win_host PUBLIC mfg_pacing)
        endif()
    endif()
endif()

# ---- 测试 -------------------------------------------------------------
enable_testing()
add_subdirectory(tests)

# ---- 工具（跨平台冒烟）------------------------------------------------
option(MGPU_BUILD_TOOLS "Build cross-platform smoke tools" ON)
if (MGPU_BUILD_TOOLS)
    add_subdirectory(tools)
endif()
