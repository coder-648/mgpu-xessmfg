add_executable(mgpu_core_tests test_core.cpp)
target_link_libraries(mgpu_core_tests PRIVATE mgpu_core)
add_test(NAME mgpu_core_tests COMMAND mgpu_core_tests)

add_executable(mgpu_transport_tests test_transport.cpp)
target_link_libraries(mgpu_transport_tests PRIVATE mgpu_core)
add_test(NAME mgpu_transport_tests COMMAND mgpu_transport_tests)

add_executable(mgpu_metrics_tests test_metrics.cpp)
target_link_libraries(mgpu_metrics_tests PRIVATE mgpu_core)
add_test(NAME mgpu_metrics_tests COMMAND mgpu_metrics_tests)

add_executable(mgpu_present_tests test_present.cpp)
target_link_libraries(mgpu_present_tests PRIVATE mgpu_core)
add_test(NAME mgpu_present_tests COMMAND mgpu_present_tests)

add_executable(mgpu_runtime_tests test_runtime.cpp)
target_link_libraries(mgpu_runtime_tests PRIVATE mgpu_core)
add_test(NAME mgpu_runtime_tests COMMAND mgpu_runtime_tests)

add_executable(mgpu_consumer_tests test_consumer.cpp)
target_link_libraries(mgpu_consumer_tests PRIVATE mgpu_core)
add_test(NAME mgpu_consumer_tests COMMAND mgpu_consumer_tests)

add_executable(mgpu_integration_tests test_integration.cpp)
target_link_libraries(mgpu_integration_tests PRIVATE mgpu_core)
add_test(NAME mgpu_integration_tests COMMAND mgpu_integration_tests)

add_executable(mgpu_proto_tests test_proto.cpp)
target_link_libraries(mgpu_proto_tests PRIVATE mgpu_core)
add_test(NAME mgpu_proto_tests COMMAND mgpu_proto_tests)

add_executable(mgpu_producer_tests test_producer.cpp)
target_link_libraries(mgpu_producer_tests PRIVATE mgpu_core)
add_test(NAME mgpu_producer_tests COMMAND mgpu_producer_tests)

add_executable(mgpu_consumer_pipeline_tests test_consumer_pipeline.cpp)
target_link_libraries(mgpu_consumer_pipeline_tests PRIVATE mgpu_core)
add_test(NAME mgpu_consumer_pipeline_tests COMMAND mgpu_consumer_pipeline_tests)

add_executable(mgpu_capture_tests test_capture.cpp)
target_link_libraries(mgpu_capture_tests PRIVATE mgpu_core)
add_test(NAME mgpu_capture_tests COMMAND mgpu_capture_tests)

add_executable(mgpu_work_sampler_tests test_work_sampler.cpp)
target_link_libraries(mgpu_work_sampler_tests PRIVATE mgpu_core)
add_test(NAME mgpu_work_sampler_tests COMMAND mgpu_work_sampler_tests)

add_executable(mgpu_cap_loop_tests test_cap_loop.cpp)
target_link_libraries(mgpu_cap_loop_tests PRIVATE mgpu_core)
add_test(NAME mgpu_cap_loop_tests COMMAND mgpu_cap_loop_tests)

add_executable(mgpu_metrics_writer_tests test_metrics_writer.cpp)
target_link_libraries(mgpu_metrics_writer_tests PRIVATE mgpu_core)
add_test(NAME mgpu_metrics_writer_tests COMMAND mgpu_metrics_writer_tests)

add_executable(mgpu_presenter_tests test_presenter.cpp)
target_link_libraries(mgpu_presenter_tests PRIVATE mgpu_core)
add_test(NAME mgpu_presenter_tests COMMAND mgpu_presenter_tests)

add_executable(mgpu_consumer_runtime_tests test_consumer_runtime.cpp)
target_link_libraries(mgpu_consumer_runtime_tests PRIVATE mgpu_core)
add_test(NAME mgpu_consumer_runtime_tests COMMAND mgpu_consumer_runtime_tests)

add_executable(mgpu_producer_runtime_tests test_producer_runtime.cpp)
target_link_libraries(mgpu_producer_runtime_tests PRIVATE mgpu_core)
add_test(NAME mgpu_producer_runtime_tests COMMAND mgpu_producer_runtime_tests)

add_executable(mgpu_camera_build_tests test_camera_build.cpp)
target_link_libraries(mgpu_camera_build_tests PRIVATE mgpu_core)
add_test(NAME mgpu_camera_build_tests COMMAND mgpu_camera_build_tests)

add_executable(mgpu_xefg_constants_tests test_xefg_constants.cpp)
target_link_libraries(mgpu_xefg_constants_tests PRIVATE mgpu_core)
add_test(NAME mgpu_xefg_constants_tests COMMAND mgpu_xefg_constants_tests)

add_executable(mgpu_telemetry_tests test_telemetry.cpp)
target_link_libraries(mgpu_telemetry_tests PRIVATE mgpu_core)
add_test(NAME mgpu_telemetry_tests COMMAND mgpu_telemetry_tests)

add_executable(mgpu_xm_protocol_tests test_xm_protocol.cpp)
target_link_libraries(mgpu_xm_protocol_tests PRIVATE mgpu_core)
add_test(NAME mgpu_xm_protocol_tests COMMAND mgpu_xm_protocol_tests)

# ★ 2026-12-27（89 §2 / 90）：FG 数据有效性（Producer 判定 + Consumer DataHold1X）
add_executable(mgpu_fg_data_validity_tests test_fg_data_validity.cpp)
target_link_libraries(mgpu_fg_data_validity_tests PRIVATE mgpu_core)
add_test(NAME mgpu_fg_data_validity_tests COMMAND mgpu_fg_data_validity_tests)

add_executable(mgpu_fg_reference_tests test_fg_reference.cpp)
target_include_directories(mgpu_fg_reference_tests PRIVATE ${CMAKE_SOURCE_DIR}/include)
add_test(NAME mgpu_fg_reference_tests COMMAND mgpu_fg_reference_tests)

add_executable(mgpu_stream_plan_tests test_stream_plan.cpp)
target_include_directories(mgpu_stream_plan_tests PRIVATE ${CMAKE_SOURCE_DIR}/include)
add_test(NAME mgpu_stream_plan_tests COMMAND mgpu_stream_plan_tests)

# P1：ABI 契约（third_party/mgpu_contract）+ xm v1 协议 + DfSync flavor 规则
add_executable(mgpu_fg_contract_tests test_fg_contract.cpp)
target_link_libraries(mgpu_fg_contract_tests PRIVATE mgpu_core)
add_test(NAME mgpu_fg_contract_tests COMMAND mgpu_fg_contract_tests)

# P1-7：会话/ACK 水位/槽回收 + env 值解析 + acc_p50/p90
add_executable(mgpu_xm_session_tests test_xm_session.cpp)
target_link_libraries(mgpu_xm_session_tests PRIVATE mgpu_core)
add_test(NAME mgpu_xm_session_tests COMMAND mgpu_xm_session_tests)

# P2：16 槽布局 / marker 量程 / 相机填充 / 三时间戳（纯逻辑）
add_executable(mgpu_p2_pure_tests test_p2_pure.cpp)
target_link_libraries(mgpu_p2_pure_tests PRIVATE mgpu_core)
add_test(NAME mgpu_p2_pure_tests COMMAND mgpu_p2_pure_tests)

# P3：marker 4x4 多数票/修复
add_executable(mgpu_p3_pure_tests test_p3_pure.cpp)
target_link_libraries(mgpu_p3_pure_tests PRIVATE mgpu_core)
add_test(NAME mgpu_p3_pure_tests COMMAND mgpu_p3_pure_tests)

# P4：MeasureWindow + ConsumerControl（shift_gen/pace 发布）
add_executable(mgpu_p4_pure_tests test_p4_pure.cpp)
target_link_libraries(mgpu_p4_pure_tests PRIVATE mgpu_core)
add_test(NAME mgpu_p4_pure_tests COMMAND mgpu_p4_pure_tests)

# P5：OutputStats + Telemetry schema/事件导出
add_executable(mgpu_p5_pure_tests test_p5_pure.cpp)
target_link_libraries(mgpu_p5_pure_tests PRIVATE mgpu_core)
add_test(NAME mgpu_p5_pure_tests COMMAND mgpu_p5_pure_tests)

# P6：ini_map / deploy_plan / launch_plan
add_executable(mgpu_p6_pure_tests test_p6_pure.cpp)
target_link_libraries(mgpu_p6_pure_tests PRIVATE mgpu_core)
add_test(NAME mgpu_p6_pure_tests COMMAND mgpu_p6_pure_tests)

# P7：输入 quirks（默认 log、未知 exe 不修正）
add_executable(mgpu_p7_pure_tests test_p7_pure.cpp)
target_link_libraries(mgpu_p7_pure_tests PRIVATE mgpu_core)
add_test(NAME mgpu_p7_pure_tests COMMAND mgpu_p7_pure_tests)

# P8/块 24：叠加窗口 / OSD / 输入穿透纯策略（样式/relay/维护/锚点/重画节流）
add_executable(mgpu_overlay_input_tests test_overlay_input.cpp)
target_link_libraries(mgpu_overlay_input_tests PRIVATE mgpu_core)
add_test(NAME mgpu_overlay_input_tests COMMAND mgpu_overlay_input_tests)

# 块 26（P2）：prepared ring + acquire_next 取帧策略（纯逻辑）
add_executable(mgpu_p2_infra_tests test_p2_infra.cpp)
target_link_libraries(mgpu_p2_infra_tests PRIVATE mgpu_core)
add_test(NAME mgpu_p2_infra_tests COMMAND mgpu_p2_infra_tests)

# 块 26（P1）：producer credit 闸门（in_flight_max / 基线锚定 / 超时 stall）
add_executable(mgpu_credit_gate_tests test_credit_gate.cpp)
target_link_libraries(mgpu_credit_gate_tests PRIVATE mgpu_core)
add_test(NAME mgpu_credit_gate_tests COMMAND mgpu_credit_gate_tests)

# 块 25：批调度（gate / frameRenderTime / starve）—— VRR + 波动输入的执行规范
add_executable(mgpu_batch_scheduler_tests test_batch_scheduler.cpp)
target_link_libraries(mgpu_batch_scheduler_tests PRIVATE mgpu_core)
add_test(NAME mgpu_batch_scheduler_tests COMMAND mgpu_batch_scheduler_tests)

# 块 28（P0）：VRR 宿主的纯逻辑 —— 判定状态机 / 呈现模式 / VRR 带 / D 慢跟随
add_executable(mgpu_vrr_host_tests test_vrr_host.cpp)
target_link_libraries(mgpu_vrr_host_tests PRIVATE mgpu_core)
add_test(NAME mgpu_vrr_host_tests COMMAND mgpu_vrr_host_tests)

# 块 29（P12）：双卡安全治理器（takeover 的过载/停滞暂停 + 迟滞恢复，纯逻辑）
add_executable(mgpu_pacing_governor_tests test_pacing_governor.cpp)
target_link_libraries(mgpu_pacing_governor_tests PRIVATE mgpu_core)
add_test(NAME mgpu_pacing_governor_tests COMMAND mgpu_pacing_governor_tests)

# 块 33：会话/角色/动作表（生产者自治 vs 消费者连接运行、租约判活、动作表，纯逻辑）
add_executable(mgpu_session_tests test_session.cpp)
target_link_libraries(mgpu_session_tests PRIVATE mgpu_core)
add_test(NAME mgpu_session_tests COMMAND mgpu_session_tests)

# 块 33 §7：多 worker 会话成员表（TaskType 覆盖 / healthy / 成员增删 / 动作表，纯逻辑）
add_executable(mgpu_session_registry_tests test_session_registry.cpp)
target_link_libraries(mgpu_session_registry_tests PRIVATE mgpu_core)
add_test(NAME mgpu_session_registry_tests COMMAND mgpu_session_registry_tests)

# 块 33 统一端到端：生产者+消费者+registry 同一 DfSync 全生命周期（连接/掉线/重连/断连）
add_executable(mgpu_session_e2e_tests test_session_e2e.cpp)
target_link_libraries(mgpu_session_e2e_tests PRIVATE mgpu_core)
add_test(NAME mgpu_session_e2e_tests COMMAND mgpu_session_e2e_tests)

# 块 33：参数化升 k 规划器（预限帧）+ 生产端 limiter 用 df_lim_k
add_executable(mgpu_k_planner_tests test_k_planner.cpp)
target_link_libraries(mgpu_k_planner_tests PRIVATE mgpu_core)
add_test(NAME mgpu_k_planner_tests COMMAND mgpu_k_planner_tests)

# 能力上限估计（k_capacity.h）：用 work/wait/period 三元组在**节流下**反推
# 渲染卡真实上限（nat），并给出"能降/该升"的判据与 Infeasible 边界。
add_executable(mgpu_k_capacity_tests test_k_capacity.cpp)
target_link_libraries(mgpu_k_capacity_tests PRIVATE mgpu_core)
add_test(NAME mgpu_k_capacity_tests COMMAND mgpu_k_capacity_tests)

# 配对率统计口径（pair_rate.h）：miss 按"每个新颜色一次"计 + 滚动窗口，
# 修 2026-12-12 真机的 "misses=27397/秒" 与 "cum 永久钉死" 两个口径问题。
add_executable(mgpu_pair_rate_tests test_pair_rate.cpp)
target_link_libraries(mgpu_pair_rate_tests PRIVATE mgpu_core)
add_test(NAME mgpu_pair_rate_tests COMMAND mgpu_pair_rate_tests)

# 块 34：抖动缓冲时钟（flip_buffer_clock.h）——率/相位/目标缓冲 + 反自锁（纯核）
# 用例与 MFG-Unlocker V1.7.1 的 flip_queue_tests 对应；纯核、Linux 可跑。
add_executable(mgpu_flip_buffer_clock_tests test_flip_buffer_clock.cpp)
target_link_libraries(mgpu_flip_buffer_clock_tests PRIVATE mgpu_core)
add_test(NAME mgpu_flip_buffer_clock_tests COMMAND mgpu_flip_buffer_clock_tests)

# 块 38：cap 的 AIMD 能力跟踪器（cap_aimd.h）—— 小步探针替代"全量放开采样"
add_executable(mgpu_cap_aimd_tests test_cap_aimd.cpp)
target_link_libraries(mgpu_cap_aimd_tests PRIVATE mgpu_core)
add_test(NAME mgpu_cap_aimd_tests COMMAND mgpu_cap_aimd_tests)

# 块 37：OptiScaler flip meter 纯核（flip_os_plan.h）——绝对网格 + 闭环跟随
add_executable(mgpu_flip_os_plan_tests test_flip_os_plan.cpp)
target_link_libraries(mgpu_flip_os_plan_tests PRIVATE mgpu_core)
add_test(NAME mgpu_flip_os_plan_tests COMMAND mgpu_flip_os_plan_tests)

add_executable(mgpu_flip_meter_cadence_tests test_flip_meter_cadence.cpp)
target_link_libraries(mgpu_flip_meter_cadence_tests PRIVATE mgpu_core)
add_test(NAME mgpu_flip_meter_cadence_tests COMMAND mgpu_flip_meter_cadence_tests)

# 块 34：flip queue 的批次身份判定（flip_batch.h）——只有认得出同一批的输出才挂闸门
add_executable(mgpu_flip_batch_tests test_flip_batch.cpp)
target_link_libraries(mgpu_flip_batch_tests PRIVATE mgpu_core)
add_test(NAME mgpu_flip_batch_tests COMMAND mgpu_flip_batch_tests)

# 块 34：FSR-lane 倍率调节器（k_gear_sw.h）—— 固定 H + cap=H/k + 窗口级 k 搜索
add_executable(mgpu_k_gear_sw_tests test_k_gear_sw.cpp)
target_link_libraries(mgpu_k_gear_sw_tests PRIVATE mgpu_core)
add_test(NAME mgpu_k_gear_sw_tests COMMAND mgpu_k_gear_sw_tests)

# 块 35：深度 1 交接（prep_slot.h）—— Free→Filled→Consuming→Free + quit 不丢槽
add_executable(mgpu_pf_slot_tests test_pf_slot.cpp)
target_link_libraries(mgpu_pf_slot_tests PRIVATE mgpu_core)
add_test(NAME mgpu_pf_slot_tests COMMAND mgpu_pf_slot_tests)

# v4 V1：名义 vblank 的相位锁定（vblank_pll.h）—— 迟到跳格 / 慢速 PLL / 坏样本夹紧
add_executable(mgpu_vblank_pll_tests test_vblank_pll.cpp)
target_link_libraries(mgpu_vblank_pll_tests PRIVATE mgpu_core)
add_test(NAME mgpu_vblank_pll_tests COMMAND mgpu_vblank_pll_tests)

# v4 V2：vsync 带 k 环（k_band_vsync.h）—— k·in ∈ [0.92C, C]，滞回 + dwell + 饱和
add_executable(mgpu_k_band_vsync_tests test_k_band_vsync.cpp)
target_link_libraries(mgpu_k_band_vsync_tests PRIVATE mgpu_core)
add_test(NAME mgpu_k_band_vsync_tests COMMAND mgpu_k_band_vsync_tests)
# 2026-12-16：配对协议版本化（pair_protocol.h；v1/v2 并行 + TransportPlan 集成）
add_executable(mgpu_pair_protocol_tests test_pair_protocol.cpp)
target_link_libraries(mgpu_pair_protocol_tests PRIVATE mgpu_core)
add_test(NAME mgpu_pair_protocol_tests COMMAND mgpu_pair_protocol_tests)

# 2026-12-21：动态 MFG 选择器（k_selector.h）—— OptiScaler XeFG_DynamicCount 等效（capped/free、滞回带、hold、hitch）
add_executable(mgpu_k_selector_tests test_k_selector.cpp)
target_link_libraries(mgpu_k_selector_tests PRIVATE mgpu_core)
add_test(NAME mgpu_k_selector_tests COMMAND mgpu_k_selector_tests)

# 2026-12-21（66）：双卡动态帧上限选择器（k_ceiling.h）—— 供给尾部/容量表/批计数状态机/证据门控降档
add_executable(mgpu_k_ceiling_tests test_k_ceiling.cpp)
target_link_libraries(mgpu_k_ceiling_tests PRIVATE mgpu_core)
add_test(NAME mgpu_k_ceiling_tests COMMAND mgpu_k_ceiling_tests)

