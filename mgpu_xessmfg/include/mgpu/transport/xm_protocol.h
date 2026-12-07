// ============================================================================
//  mgpu_xessmfg / transport / xm_protocol.h
//
//  **自有传输协议 v1**（可移植 POD；Track B 干净重写用）。设计见方案 §6：
//   · 独立命名，固定容量（16 槽 / 2 流：MV、Depth），去 codec/scar/marker_tile/颜色流。
//   · 就绪 = frames[].published + fence_forward[]（跨卡 fence）；无 dead `ready` 字段。
//   · consumer_session + request_mask 会话握手；consumed[] ack。
//   · 颜色只走 WGC（协议不含颜色流）。
//  逻辑与验证版等价，但结构精简、语义单一。header-only、无 Windows 依赖。
// ============================================================================
#pragma once
#include <cstdint>
#include <cstddef>

namespace mgpu::fg::xm {

inline constexpr uint32_t kVersion     = 3u;   // §27.16 池共享句柄
inline constexpr uint32_t kMagic       = 0x31564D58u;   // 'XMV1'
inline constexpr uint32_t kFlavor      = 0x584D4647u;   // 'XMFG'
inline constexpr const char* kName     = "Local\\mgpu_xessmfg_v1";
// 档位切换（渲染分辨率变化）需要重建槽/映射。数据映射名带 generation，
// 另有一个固定名字的小 anchor 指向当前数据映射；consumer 轮询 anchor。
inline constexpr const char* kAnchorName = "Local\\mgpu_xessmfg_v1_anchor";

struct XmAnchor {
    uint32_t magic = kMagic;
    uint32_t version = kVersion;
    uint32_t generation = 0;      // 每次重建 +1（最后写）
    uint32_t width = 0, height = 0;
    uint32_t slots = 0;
    char     data_name[80]{};     // 当前数据映射名
};

inline constexpr uint32_t kMaxSlots    = 16u;
inline constexpr uint32_t kMaxPools    = 4u;    // §27.16 消费者池（共享给生产者直写）
inline constexpr uint32_t kMaxStreams  = 4u;   // 0=MV 1=Depth 2=UI 3=HUDless
inline constexpr uint32_t kStreamMaxW  = 3840u;
inline constexpr uint32_t kStreamMaxH  = 2160u;

inline constexpr uint32_t kStreamMv       = 0u;
inline constexpr uint32_t kStreamDepth    = 1u;
inline constexpr uint32_t kStreamUi       = 2u;   // UI 颜色+alpha（直通 alpha）
inline constexpr uint32_t kStreamHudless  = 3u;   // 标题/生产者提供的干净 HUDless

// consumer -> producer 请求位（production 可按需只做需要的流）
inline constexpr uint32_t kReqMv       = 1u << 0;
inline constexpr uint32_t kReqDepth    = 1u << 1;
inline constexpr uint32_t kReqMeta     = 1u << 2;

// 帧标志（与 §6/相机约定一致）
inline constexpr uint32_t kFrameDepthInverted = 1u << 0;
inline constexpr uint32_t kFrameMvActive      = 1u << 1;
inline constexpr uint32_t kFrameMvJittered    = 1u << 2;
inline constexpr uint32_t kFrameHiResMv       = 1u << 3;
inline constexpr uint32_t kFrameHasCamera     = 1u << 4;
inline constexpr uint32_t kFrameHasMatrix     = 1u << 5;
inline constexpr uint32_t kFrameResetHistory  = 1u << 6;
inline constexpr uint32_t kFrameMvInvertX     = 1u << 7;
inline constexpr uint32_t kFrameMvInvertY     = 1u << 8;
inline constexpr uint32_t kFrameHasUi         = 1u << 9;   // producer 真的提供了 UI/patch

inline constexpr uint64_t align64k(uint64_t v) { return (v + 65535ull) & ~65535ull; }

struct XmStreamShared {
    uint32_t width = 0, height = 0, format = 0;  // 内容尺寸/格式（DXGI_FORMAT）
    uint64_t offset = 0;                          // 槽 0 在映射内字节偏移
    uint64_t slot_size = 0;                       // 每槽字节（64KB 对齐）
    uint32_t slot_w = 0, slot_h = 0;              // 放置容量（行距来源）
    uint32_t slots = 0;                           // = kMaxSlots
    uint32_t codec = 0;                           // 1 = 槽里是无损码流字节（32x8 tile）
};

struct XmFrameShared {
    uint32_t frame_id = 0;                        // marker 12-bit
    uint32_t render_w = 0, render_h = 0;
    uint64_t frame_key = 0;                       // 配对键
    uint64_t qpc_ms = 0;
    float    jitter_x = 0.0f, jitter_y = 0.0f;
    float    mv_scale_x = 1.0f, mv_scale_y = 1.0f;
    float    near_plane = 0.0f, far_plane = 0.0f, vfov_rad = 0.0f;
    float    view_to_clip[16]{};
    uint32_t flags = 0;
    uint64_t published = 0;                       // 该槽 fence 值（就绪依据；无 ready 字段）
    uint64_t qpc_us = 0;                          // 真实 QPC 微秒（跨进程同一时钟；D/延迟用它）
};

struct XmControl {
    uint32_t magic = kMagic;
    uint32_t version = kVersion;
    uint32_t flavor = kFlavor;
    uint32_t slots = kMaxSlots;
    uint32_t stream_count = kMaxStreams;
    uint32_t generation = 0;
    uint64_t mapping_size = 0;
    uint32_t producer_pid = 0;
    uint32_t _pad0 = 0;
    uint64_t producer_luid = 0;
    XmStreamShared streams[kMaxStreams]{};
    XmFrameShared  frames[kMaxSlots]{};
    uint64_t fence_forward[kMaxSlots]{};          // NT handle 值（producer 进程内有效）
    uint64_t consumed[kMaxSlots]{};               // consumer ack（= published）
    uint64_t consumer_session = 0;                // consumer 启动写，变化触发重置
    uint32_t request_mask = 0;
    uint32_t _pad1 = 0;
    // §27.16 方案A：消费者把「池纹理」共享给生产者，生产者直接把 MV/Depth 拷进池，
    //   于是消费者侧零拷贝、且喂给 XeFG 的仍是它认可的 committed/UNKNOWN 池资源。
    //   生产者优先写法：可用时**只写池**（不写槽），成本与原来相同。
    uint32_t pool_count = 0;                      // 0 = 未启用
    uint32_t consumer_pid = 0;                    // 池句柄所属进程（producer DuplicateHandle 用）
    uint32_t pool_w = 0, pool_h = 0;              // 池尺寸（MV/Depth 同尺寸）
    uint32_t _pad2 = 0;
    uint64_t pool_mv_handle[kMaxPools]{};         // R16G16_FLOAT
    uint64_t pool_dp_handle[kMaxPools]{};         // R32_FLOAT
    uint64_t pool_filled_seq[kMaxPools]{};        // 生产者写完该池的 seq（消费者据此判断可直用）
    uint64_t pool_last_seq = 0;                   // 诊断：最近一次写池的 seq
    // 诊断
    uint64_t frames_published = 0;
    uint32_t overrun = 0, no_slot = 0;
};

// 纹理数据起点（控制块之后，64KB 对齐）
inline constexpr uint64_t kDataStart = align64k(sizeof(XmControl));
static_assert(kDataStart >= sizeof(XmControl), "data must start after control block");

// 发布槽：seq 单调，槽号 = seq % slots（与验证版一致）。
inline uint32_t slot_for_seq(uint64_t seq, uint32_t slots) {
    return slots ? static_cast<uint32_t>(seq % slots) : 0u;
}

}  // namespace mgpu::fg::xm
