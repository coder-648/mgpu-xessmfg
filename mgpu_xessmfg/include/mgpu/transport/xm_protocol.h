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
#include "mgpu/proto/sl_raw.h"

namespace mgpu::fg::xm {

// v4（2026-12-11 定版，13 §13.8 canonical）：
//   · 传输形态声明：`codec_required / unsupported / unsupported_reason / degraded`。
//     默认形态 = **100% + 无损码流 + 独立队列 + 完整元数据 + UI patch**（消费者重建
//     HUDless）。生产者或消费者做不到这一形态时，**直接声明不支持**并停在上屏
//     （1X），不允许静默退回"纹理槽 / 升降采样拷贝"；降级方案要等我们这边测完
//     再显式打开（`degraded=1`）。
//   · `XmFrameShared` 补齐验证版 FrameShared 的完整元数据（output / pub_seq /
//     present_id / frame_time / 相机三轴 / 前后帧 clip 矩阵）。
//   · 游戏自己提供的 UI 流不再使用：stream UI 的语义固定为 **HUDless patch**。
// v5：XmFrameShared 末尾追加 interp_w/interp_h（SL HUDless 逻辑尺寸 → XeFG 插值 rect）。
// v6：XmFrameShared 末尾追加 sl_raw（Streamline 原始 Constants/tag 快照，dump/replay 用）。
// v7（2026-12-23，76 顶层 epoch）：XmFrameShared 末尾追加 epoch；XmControl 末尾追加
//   epoch/worker_epoch/producer_ready_epoch/worker_ready_epoch。两端必须同步升级。
// v8（2026-12-25，V29 按流单独 fence）：XmFrameShared 末尾追加 data_fence。
//   `published` = 编码完成（快）；`data_fence` = DMA/拷贝完成（慢；0 = 无 DMA，同 published）。
inline constexpr uint32_t kVersion     = 8u;   // §27.16 池句柄 + 13 §13.8 canonical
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
// ★ 2026-12-19（stream 颜色协议）：本 publication **只有颜色**（菜单/FG off）：
//   槽里没有 MV/DP/UI（producer 未记录/未编码），消费端按 1X 直通呈现（跳过 MV 解码/tag）。
inline constexpr uint32_t kFrameColourOnly    = 1u << 10;
// ★ 2026-12-27（docs/rewrite/89 §2 / 90：FG 数据有效性）：
//   game FG 仍 ON，但本帧数据不完整/不正确 → producer 不发 full record，改发
//   `kFrameColourOnly | kFrameDataInvalid | (reason << 13)` 的 1X 真帧保活 publication；
//   消费端 DataHold1X 只呈真帧、保持 session/worker/k，不当作 game FG off。
inline constexpr uint32_t kFrameDataInvalid   = 1u << 11;
// 相机/矩阵缺失 → 显式 fallback 标记（帧仍有效；消费端可用于相机来源切换 hold/日志）。
inline constexpr uint32_t kFrameCameraFallback = 1u << 12;
// reason 字段：flags[16:13]（0..15，见 mgpu/transport/fg_data_validity.h data::Reason）
inline constexpr uint32_t kFrameDataReasonShift = 13u;
inline constexpr uint32_t kFrameDataReasonMask  = 0xFu << kFrameDataReasonShift;
inline constexpr uint32_t frame_data_reason_of(uint32_t flags) {
    return (flags & kFrameDataReasonMask) >> kFrameDataReasonShift;
}
inline constexpr uint32_t frame_data_reason_set(uint32_t flags, uint32_t reason) {
    return (flags & ~kFrameDataReasonMask) |
           ((reason & 0xFu) << kFrameDataReasonShift);
}

inline constexpr uint64_t align64k(uint64_t v) { return (v + 65535ull) & ~65535ull; }

struct XmStreamShared {
    uint32_t width = 0, height = 0, format = 0;  // 内容尺寸/格式（DXGI_FORMAT）
    uint64_t offset = 0;                          // 槽 0 在映射内字节偏移
    uint64_t slot_size = 0;                       // 每槽字节（64KB 对齐）
    uint32_t slot_w = 0, slot_h = 0;              // 放置容量（行距来源）
    uint32_t slots = 0;                           // = kMaxSlots
    uint32_t codec = 0;                           // 1 = 槽里是无损码流字节（32x8 tile）
    // ★ 2026-12-14（传输协议协商）：这条流实际使用的编码 lane（见 xm_transport.h）。
    //   0 = 未知（老生产者）⇒ 消费者退回自己的 env；1 legacy / 2 fr / 3 raw。
    uint32_t lane = 0;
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
    // ---- v4：完整元数据（对齐验证版 FrameShared；见 12 §12.2.6 / 13 §13.8）----
    //   规则：**先写本结构体，最后才 Signal 槽 fence**（验证版 4725-4727 的顺序），
    //   否则消费端拿到新 fence 时可能读到上一次发布留下的相机/抖动 → 插值抖一帧。
    uint32_t output_w = 0, output_h = 0;          // 上采样输出（= 颜色/面板尺寸）
    uint32_t present_id = 0;                      // 帧呈现令牌（配对/诊断）
    uint32_t _pad_v4 = 0;
    uint64_t pub_seq = 0;                         // 全局发布序号（唯一排序键，ACL 用）
    uint64_t matrix_tick_ms = 0;                  // view_to_clip 的采样时刻（0 = 无效）
    float    frame_time_ms = 0.0f;                // 生产者测得的帧间隔（EMA）
    float    mv_invalid_value = 0.0f;             // MV 无效值（游戏声明，缺省 0）
    float    camera_pos[3]{};                     // 相机三轴（Streamline sl::Constants）
    float    camera_up[3]{};
    float    camera_right[3]{};
    float    camera_fwd[3]{};
    float    clip_to_prev_clip[16]{};              // 上一帧 clip 矩阵（DLSSG.ClipToPrevClip）
    float    prev_clip_to_clip[16]{};              // 上一帧 -> 本帧
    // ★ 2026-12-19（逐流帧号/码流长度）：区分 colour(present) 与 mv/dp(record) 的来源帧；
    //   producer 填：rec_key_mv/dp = Evaluate 的 f->seq；pres_key = 本次 Present 计数；
    //   coded_len[3] = 各流有效码流字节（0=未知，dump 按容量）。
    uint64_t rec_key_mv = 0;
    uint64_t rec_key_dp = 0;
    uint64_t pres_key = 0;
    uint32_t coded_len[3] = { 0u, 0u, 0u };
    uint32_t _pad_v5 = 0;
    // ---- v5：插值 rect（OptiScaler Streamline_Inputs.cpp:418-421 + XeFG_Dx12.cpp:944-992）----
    //   SL HUDless 的逻辑尺寸（sl::ResourceTag::extent 优先，producer 从 HUDless 流尺寸写入）。
    //   0 = 未提供 / 未启用 HUDless 流 → 插值区域 = 整个输出（全屏）。
    uint32_t interp_w = 0u;
    uint32_t interp_h = 0u;
    uint32_t _pad_v6 = 0u;
    // ---- v6：Streamline 原始输入快照（未加工）：sl::Constants 全字段 + tag 元数据 ----
    //   只有 SL lane 用共享块填入（xm_record 从跨 DLL 块拷入）；其它 lane valid=0。
    ::mgpu::fg::SlRawSnapshot sl_raw{};
    // ---- v7（76 epoch 边界）：本帧所属会话 epoch（与 FgLink.req_epoch/worker_epoch 同源）。
    //   consumer 只消费 epoch == 自己 session 的帧；旧 consumer/旧布局的残留帧天然被丢弃。
    uint32_t epoch = 0u;
    // ---- v8（V29 按流单独 fence）：数据就绪的槽 fence 值（编码后的 DMA/拷贝完成）。
    //   published 只在**编码完成**时 signal（快，consumer 可据此早 acquire/prepare）；
    //   DMA 完成后在**同一槽 fence** 上再 signal 更高值 data_fence（单调：DMA 队列先
    //   Wait(published) 再 Signal(data_fence)）。0 = 本帧无 DMA（数据在 published 时已就绪）。
    uint64_t data_fence = 0ull;
};

// v8：帧数据（读槽里字节）就绪的 fence 值 —— data_fence==0 退化为 published（无 DMA/旧生产者）
inline uint64_t data_fence_of(const XmFrameShared& fm) {
    return (fm.data_fence != 0ull) ? fm.data_fence : fm.published;
}

// 由帧元数据算 XeFG 的插值 rect：HUDless 逻辑尺寸作区域；比输出小则在输出中居中
// （OptiScaler XeFG_Dx12.cpp:958-966 的 calculatedLeft/Top）；否则全屏 (0,0,W,H)。
inline void interp_rect_from_frame(const XmFrameShared& fm, uint32_t canvasW, uint32_t canvasH,
                                   uint32_t& baseX, uint32_t& baseY,
                                   uint32_t& rectW, uint32_t& rectH) {
    baseX = 0u; baseY = 0u; rectW = canvasW; rectH = canvasH;
    if (canvasW == 0u || canvasH == 0u) { return; }
    if (fm.interp_w >= 64u && fm.interp_h >= 64u &&
        fm.interp_w <= canvasW && fm.interp_h <= canvasH &&
        (fm.interp_w != canvasW || fm.interp_h != canvasH)) {
        rectW = fm.interp_w;
        rectH = fm.interp_h;
        baseX = (canvasW - rectW) / 2u;
        baseY = (canvasH - rectH) / 2u;
    }
}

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
    // ---- v4：传输形态声明（13 §13.8）----
    //   `codec_required=1` 是生产者写下的"本次会话按 canonical 形态生产"。
    //   `unsupported=1` 表示生产者自己判定当前硬件/组合做不到（reason 见 kXmUnsupported*），
    //   此时它**不会**退回纹理槽/升降采样；消费端看到后直接上屏（1X）并打印原因。
    //   `degraded=1` 是显式打开的降级实验路径（升降采样拷贝 / 内联拷贝），默认永远 0。
    uint32_t codec_required = 0;
    uint32_t unsupported = 0;
    uint32_t unsupported_reason = 0;
    uint32_t degraded = 0;
    // ---- 配对协议运行时状态（v1/v2 并行；追加在末尾，已有字段偏移不变）----
    //   consumer 选择并写入 pair_proto_ver/proto/flags（effective）；
    //   producer 写 pair_proto_caps；consumer 更新 pair_watermark_* 供 v2 生产者限发。
    uint32_t pair_proto_ver = 0;       // PairProtocolSpec.version（0 = 尚未协商）
    uint32_t pair_proto = 0;           // effective protocol id（1=v1,2=v2）
    uint32_t pair_flags = 0;
    uint32_t pair_proto_caps = 0;      // producer 能力位（kPairCap*）
    uint64_t pair_watermark_key = 0;   // consumer 最近成功使用/重锚的完整 frame_key
    uint32_t pair_watermark_seq12 = 0;
    uint32_t pair_watermark_ms12 = 0;
    uint64_t pair_stat_miss = 0;       // consumer 侧统计（诊断/对齐）
    uint64_t pair_stat_reanchor = 0;
    // ---- v7：epoch 握手（76）----
    uint32_t epoch = 0u;                // producer 当前 epoch（=本布局所属 epoch）
    uint32_t worker_epoch = 0u;         // worker HELLO（写入它要服务的 epoch）
    uint32_t producer_ready_epoch = 0u; // producer 完成该 epoch reset+layout
    uint32_t worker_ready_epoch = 0u;   // worker 完成映射/预热
};

// ---------------------------------------------------------------- canonical 判定
// 13 §13.8（2026-12-11 定版）：无损码流是**唯一的默认传输形态**。
//   · 100% 内容（不降采样；升降采样拷贝属于"测完再开"的降级方案）；
//   · MV / depth / UI patch 三条流都必须是码流字节槽（codec=1）；
//   · UI 流的语义固定为 HUDless patch（游戏自己的 UI 流不使用）；
//   · 任何一条不满足 = **不支持**，调用方直接告知，不得静默降级。
inline constexpr uint32_t kXmUnsupportedNone        = 0u;
inline constexpr uint32_t kXmUnsupportedCodecInit   = 1u;   // 码流 CSO/PSO 不可用
inline constexpr uint32_t kXmUnsupportedCodecSlot   = 2u;   // 码流字节槽放置失败
inline constexpr uint32_t kXmUnsupportedPatchSlot   = 3u;   // patch 流（UI 槽）不可用
inline constexpr uint32_t kXmUnsupportedConsumerTex = 4u;   // 拿到纹理槽 = 非码流
inline constexpr uint32_t kXmUnsupportedVersion     = 5u;   // 协议版本不匹配
inline constexpr uint32_t kXmUnsupportedNoPatch     = 6u;   // 没有 patch 流（ui_slots=0）
inline constexpr uint32_t kXmUnsupportedCodecFmt    = 7u;   // 源格式不是 32bit/像素（宽 depth 等）

inline const char* unsupported_text(uint32_t r) {
    switch (r) {
        case kXmUnsupportedCodecInit:   return "lossless codec unavailable (CSO/PSO init failed)";
        case kXmUnsupportedCodecSlot:   return "lossless codec slot placement failed";
        case kXmUnsupportedPatchSlot:   return "hudless patch slot (stream UI) unavailable";
        case kXmUnsupportedConsumerTex: return "peer is on texture slots, codec transport required";
        case kXmUnsupportedVersion:     return "protocol version mismatch";
        case kXmUnsupportedNoPatch:     return "no hudless patch stream (ui_slots=0)";
        case kXmUnsupportedCodecFmt:    return "source format is not 32-bit/pixel (wide depth needs a convert pass)";
        default:                        return "none";
    }
}

struct CanonicalCheck {
    bool     ok = true;
    uint32_t reason = kXmUnsupportedNone;
};

// 消费端入口：现在这条会话是不是 canonical 形态？不是就**直接告知**（13 §13.8）。
inline CanonicalCheck check_canonical(const XmControl& c) {
    CanonicalCheck r{};
    if (c.version != kVersion) { r.ok = false; r.reason = kXmUnsupportedVersion; return r; }
    if (c.unsupported != 0u) {
        r.ok = false;
        r.reason = (c.unsupported_reason != 0u) ? c.unsupported_reason : kXmUnsupportedCodecInit;
        return r;
    }
    if (c.streams[kStreamMv].codec == 0u || c.streams[kStreamDepth].codec == 0u) {
        // ★★ 2026-12-14（MGPU_MV_RAW 实验）：MV/Depth 允许 **raw 纹理槽**（codec=0）。
        //   消费者有完整的 texcopy 路径（槽 COPY_DEST -> 本地纹理），不再判 UNSUPPORTED。
        //   canonical 的其它要求（version / unsupported / UI patch）不变。
        //   原判定：r.ok=false; r.reason=kXmUnsupportedConsumerTex; return r;
    }
    // H/patch 流（stream UI）不要求码流：它只承载"降采样 HUDless 的派生图"，用 raw R10
    // 纹理槽时生产者/消费者各少一个编/解码 pass（2026-12-11）。
    // ★★ 2026-12-12：UI 流**可选**（`MGPU_UI_PATCH=0`，XeFG 用 uiMode=NONE）。
    //   由**生产者**通过 `c.unsupported` 权威判定（它只在真的需要 patch 时才声明不支持）；
    //   消费者不再自行要求 UI 槽，否则合法的"无 UI 流"会话会被误判并整体停摆。
    return r;
}

// 纹理数据起点（控制块之后，64KB 对齐）
inline constexpr uint64_t kDataStart = align64k(sizeof(XmControl));
static_assert(kDataStart >= sizeof(XmControl), "data must start after control block");

// 发布槽：seq 单调，槽号 = seq % slots（与验证版一致）。
inline uint32_t slot_for_seq(uint64_t seq, uint32_t slots) {
    return slots ? static_cast<uint32_t>(seq % slots) : 0u;
}

}  // namespace mgpu::fg::xm
