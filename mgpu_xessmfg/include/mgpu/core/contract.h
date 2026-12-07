// ============================================================================
//  mgpu_xessmfg / core / contract.h
//
//  纯常量与共享枚举。**平台无关**（可在 Linux 单测）。
//  数值与线上共享协议保持一致（0=RUN 1=MEASURE 2=1X）。
// ============================================================================
#pragma once
#include <cstdint>

namespace mgpu::fg {

// ---- 时态（与 DfPaceClock::state 同值，便于直接发布） ----
inline constexpr uint32_t kStateRun     = 0u;
inline constexpr uint32_t kStateMeasure = 1u;
inline constexpr uint32_t kState1x      = 2u;

enum class FgState : uint32_t {
    Run     = kStateRun,
    Measure = kStateMeasure,
    OneX    = kState1x,
};

// ---- 决策常数 ----
inline constexpr uint32_t kKMin            = 2u;     // 面板/库不允许 1x 以下的倍数
inline constexpr uint32_t kKMaxDefault     = 6u;
inline constexpr double   kOutMinDefault   = 0.85;   // 0.85=VRR 吸收欠供；1.00=贴满

// ---- 时态机时间参数（ms） ----
inline constexpr uint64_t kExit1xDebounceMs      = 100u;  // 退出 1X 去抖
inline constexpr uint64_t kRemeasureGapMs        = 3000u; // 最小重测间隔
inline constexpr uint64_t kMeasureTimeoutMs      = 8000u; // MEASURE 超时
inline constexpr uint32_t kMeasureStableSamples  = 3u;    // 稳定判据样本数（控制节拍 100ms -> ~0.3s）
inline constexpr double   kMeasureStableRangePct = 0.05;  // 极差/中位 < 5%
// MEASURE **最短**停留：避开游戏启动期（着色器编译/关卡加载）的假抖动，
// 否则 k 会被 startup stall 拉偏，而且 XeFG 的 enable 切换正好撞在卡顿上（实测 p99 270ms）。
inline constexpr uint64_t kMeasureMinMs          = 600u;   // MEASURE 最短采样时长（起飞更快；ns≥3 已有 ~300ms 样本）

// ---- 限帧/心跳安全阀（ms，调用方换算成自己的时钟单位） ----
inline constexpr uint64_t kAckTimeoutMs = 200u;  // consumer 心跳缺失超过它 -> 豁免限帧

// ============================================================================
//  会话 / 连接生命周期（与模式 FSM 正交；见 docs/rewrite/33_ROLE_SESSION_CONTROL_PLANE.md）
//
//  区分两样东西：
//    · 生命周期（连接态）：生产者可独立运行(Standalone) 或 连接运行(ConnectedRun)；
//      消费者只有连接运行（必须先有生产者）。
//    · 模式（1X/MEASURE/RUN）：只在"连接运行"内部有效，是数据面的执行态。
//  下面的时间常数只服务于生命周期/租约，不参与模式决策。
// ============================================================================
inline constexpr uint64_t kPeerLeaseMs       = 500u;  // peer 心跳超此即判"离线"（与 DESIGN_QUEUE_PAIRING 的 500ms 一致）
inline constexpr uint64_t kDetachGraceMs      = 3000u; // 生产者断连宽限：之后才转 Standalone（并必须解除限帧）
inline constexpr uint64_t kHandshakeTimeoutMs = 400u;  // 消费者等生产者 hs_ack 的上限（超时重发基线）

// ---- 会话相位切换的"稳定后再生效"（长连接：断开<->重连不抖动、不跳步）----
inline constexpr uint64_t kAttachSettleMs  = 150u;  // 消费者在线需**持续**此久才进 Attached（去抖瞬时抖动）
inline constexpr uint64_t kConnectSettleMs = 50u;   // ack+pace 需**持续**此久才进 ConnectedRun
inline constexpr uint64_t kPhaseHoldMs     = 100u;  // 每次相位提交后**最小保持**此久，才允许下一次切换

}  // namespace mgpu::fg
