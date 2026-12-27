// ============================================================================
//  mgpu_xessmfg / transport / fg_data_validity.h
//  ★ 2026-12-27（docs/rewrite/89 §2 / 90）：**FG 数据有效性**（平台无关纯逻辑）
//
//  背景：game FG ON 但 producer 帧数据不完整/不正确（MV/DP 缺、tag 未刷新、
//  尺寸不符、相机非法、编码失败；或 consumer 侧 MV 全零/冻结、Execute 失败、
//  输出退化）时，不能把它等同于「game FG off」去拆会话/换 worker/k。
//
//  语义（89 §2.2）：**数据结构无效 ≠ game FG off**
//    · producer：逐帧判定；无效帧不发 full record，发布
//      kFrameColourOnly | kFrameDataInvalid + reason（1X 真帧保活），
//      game FG 仍 ON 时不触发 EvStreamPause / teardown。
//    · consumer：DataHold1X —— 只呈真帧 1X，session/worker/k 不动；
//      连续 N 帧有效后统一复位（prev invalid + request_cut(2) + self-pair）。
//
//  本头文件不依赖 Windows / D3D，可直接在 Linux 单测（tests/test_fg_data_validity.cpp）。
// ============================================================================
#pragma once
#include <cstdint>

namespace mgpu::fg::data {

// ---- reason（0..15 打包进 XmFrameShared.flags 的 4-bit 字段）----
inline constexpr uint32_t kOk               = 0u;
inline constexpr uint32_t kMvMissing        = 1u;   // MV 资源缺失 / 尺寸 0
inline constexpr uint32_t kDepthMissing     = 2u;   // depth 资源缺失 / 尺寸 0
inline constexpr uint32_t kMvStale          = 3u;   // MV 非本帧（tag 复用 / 声明 suspect）
inline constexpr uint32_t kDepthStale       = 4u;   // depth 非本帧
inline constexpr uint32_t kTagStale         = 5u;   // tag seq/time 未刷新（同帧复用）
inline constexpr uint32_t kDimMismatch      = 6u;   // MV/depth/声明尺寸不一致
inline constexpr uint32_t kCameraInvalid    = 7u;   // 相机/矩阵 NaN/退化
inline constexpr uint32_t kEncFail          = 8u;   // 编码/传输失败
inline constexpr uint32_t kMvZeroFrozen     = 9u;   // consumer：MV 连续全零
inline constexpr uint32_t kMvFrozen         = 10u;  // consumer：MV 连续冻结
inline constexpr uint32_t kOutputDegenerate = 11u;  // consumer：Execute 输出退化（全等真帧）
inline constexpr uint32_t kExecuteFail      = 12u;  // consumer：Execute 失败
inline constexpr uint32_t kColourStale      = 13u;  // 本帧颜色未刷新
inline constexpr uint32_t kCameraSwitch     = 14u;  // 相机来源切换（real <-> fallback）
inline constexpr uint32_t kColourOnly       = 15u;  // consumer 内部：纯 colour-only（菜单/FG off）

inline constexpr uint32_t kReasonMax = 15u;

inline const char* reason_name(uint32_t r) {
    switch (r) {
        case kOk:               return "ok";
        case kMvMissing:        return "mv_missing";
        case kDepthMissing:     return "depth_missing";
        case kMvStale:          return "mv_stale";
        case kDepthStale:       return "depth_stale";
        case kTagStale:         return "tag_stale";
        case kDimMismatch:      return "dim_mismatch";
        case kCameraInvalid:    return "camera_invalid";
        case kEncFail:          return "enc_fail";
        case kMvZeroFrozen:     return "mv_zero_frozen";
        case kMvFrozen:         return "mv_frozen";
        case kOutputDegenerate: return "output_degenerate";
        case kExecuteFail:      return "execute_fail";
        case kColourStale:      return "colour_stale";
        case kCameraSwitch:     return "camera_switch";
        case kColourOnly:       return "colour_only";
        default:                return "?";
    }
}

// ----------------------------------------------------------------------------
//  Producer（权威判定）：一帧「有效」= colour/MV/DP 本帧新鲜 + 尺寸/格式匹配
//  + 编码成功 + camera/consts 有效（缺失时显式标 camera_fallback，不判无效）。
// ----------------------------------------------------------------------------
struct ProducerFrameFacts {
    uint64_t seq = 0ull;             // f->seq（本次 Evaluate 的 tag 序号）
    uint64_t last_seq = 0ull;        // 上一次**有效**帧的 tag 序号
    uint64_t frame_qpc_ms = 0ull;    // f->frame_qpc_ms（0 = 游戏未给）
    uint64_t last_frame_qpc_ms = 0ull;
    uint64_t gseq = 0ull;            // producer 发布序号（当前帧）
    uint64_t last_gseq = 0ull;       // 上一次有效帧的发布序号
    bool     has_last_valid = false;

    bool     mv_present = false;
    bool     dp_present = false;
    bool     mv_suspect = false;     // MGPU_FG_FRAME_MV_SUSPECT（标题声明 MV 无效）
    bool     mv_fresh = true;
    bool     dp_fresh = true;
    bool     colour_fresh = true;

    uint32_t mv_w = 0u, mv_h = 0u;
    uint32_t dp_w = 0u, dp_h = 0u;
    uint32_t decl_mv_w = 0u, decl_mv_h = 0u;   // f->stream[MV].width/height 或 render_w/h
    // 仅当标题声明的 render 尺寸 == 实际 MV 资源尺寸时才强制 decl 尺寸一致
    //（SL tag.extent 可与资源 desc 合法不同：proxy 把 render_w 设为 tag.extent）。
    bool     enforce_decl_dims = true;

    bool     has_camera = false;
    bool     has_matrix = false;
    bool     camera_finite = true;

    bool     enc_ok = true;
};

struct ProducerVerdict {
    bool     valid = true;
    uint32_t reason = kOk;
    bool     camera_fallback = false;   // valid 但无相机/矩阵 → 显式 fallback 标记
};

inline ProducerVerdict producer_evaluate(const ProducerFrameFacts& f) {
    ProducerVerdict v{};
    // 同一发布帧内的第二条 record lane（同 gseq）不按 tag stale 处理。
    const bool same_frame_lane = f.has_last_valid && f.gseq != 0ull && f.gseq == f.last_gseq;
    if (!f.mv_present) {
        v.valid = false; v.reason = kMvMissing; return v;
    }
    if (!f.dp_present) {
        v.valid = false; v.reason = kDepthMissing; return v;
    }
    if (f.mv_suspect) {
        v.valid = false; v.reason = kMvStale; return v;
    }
    if (!same_frame_lane && f.has_last_valid) {
        if (f.seq != 0ull && f.last_seq != 0ull && f.seq <= f.last_seq) {
            v.valid = false; v.reason = kTagStale; return v;
        }
        if (f.seq == 0ull && f.frame_qpc_ms != 0ull && f.last_frame_qpc_ms != 0ull &&
            f.frame_qpc_ms <= f.last_frame_qpc_ms) {
            v.valid = false; v.reason = kTagStale; return v;
        }
    }
    if (!f.mv_fresh) {
        v.valid = false; v.reason = kMvStale; return v;
    }
    if (!f.dp_fresh) {
        v.valid = false; v.reason = kDepthStale; return v;
    }
    if (f.mv_w == 0u || f.mv_h == 0u || f.dp_w == 0u || f.dp_h == 0u ||
        f.mv_w != f.dp_w || f.mv_h != f.dp_h) {
        v.valid = false; v.reason = kDimMismatch; return v;
    }
    if (f.enforce_decl_dims && f.decl_mv_w != 0u && f.decl_mv_h != 0u &&
        (f.decl_mv_w != f.mv_w || f.decl_mv_h != f.mv_h)) {
        v.valid = false; v.reason = kDimMismatch; return v;
    }
    if (!f.colour_fresh) {
        v.valid = false; v.reason = kColourStale; return v;
    }
    if ((f.has_camera || f.has_matrix) && !f.camera_finite) {
        v.valid = false; v.reason = kCameraInvalid; return v;
    }
    if (!f.enc_ok) {
        v.valid = false; v.reason = kEncFail; return v;
    }
    v.camera_fallback = !(f.has_camera || f.has_matrix);
    return v;
}

// ----------------------------------------------------------------------------
//  Consumer：DataHold1X 状态机
//   · invalid / colour-only：hold_1x=true（只呈真帧 1X，不 Execute），session/worker/k 不动；
//   · 恢复迟滞：hold 中连续 recover_valid_frames 帧有效 full record 才 exit hold，
//     该帧返回 recover=true（调用方做 prev invalid + request_cut(2) + self-pair）；
//   · 轻量内容兜底：MV 连续全零 / 冻结、Execute 失败/输出退化、相机来源切换 →
//     走同一 hold + 恢复复位。
// ----------------------------------------------------------------------------
struct ConsumerDataHoldConfig {
    bool     enabled = true;
    uint32_t recover_valid_frames = 2u;   // 迟滞：连续 N 帧有效才恢复
    uint32_t mv_zero_limit = 3u;          // MV 连续全零 N 帧 → hold（0=关）
    uint32_t mv_frozen_limit = 3u;        // MV 连续冻结 N 帧 → hold（0=关）
    uint32_t camera_edge_hold_frames = 2u; // 相机来源切换后 hold N 帧（0=关）
};

struct ConsumerObservation {
    uint64_t seq = 0ull;
    uint64_t now_ms = 0ull;
    bool     publication = false;       // 本批是否取到 publication
    bool     colour_only = false;       // kFrameColourOnly（菜单/FG off 或数据无效降级）
    bool     data_invalid = false;      // kFrameDataInvalid
    uint32_t reason = kOk;              // producer 携带的 reason（可 0）
    bool     camera_fallback = false;
    bool     camera_known = true;       // false = 本帧不知道（WGC/非 packet）
    bool     mv_all_zero = false;       // 轻量内容观测
    bool     mv_same_as_prev = false;   // MV 内容指纹与上一帧相同
    bool     execute_failed = false;    // 上一批 Execute 失败
    bool     output_degenerate = false; // 上一批输出退化（全等真帧）
};

struct ConsumerStep {
    bool     hold_1x = false;      // 本批按 1X real-only 处理（不 Execute / 不喂 iv_in）
    bool     enter_hold = false;   // 刚进入 hold（打印 `[fg-data] hold`）
    bool     recover = false;      // 刚退出 hold（统一复位 + 打印 `[fg-data] recovered`）
    bool     hold_active = false;  // 步进后是否仍处于 hold
    uint32_t reason = kOk;         // enter/hold：hold 原因；recover：被恢复的 hold 原因
    uint32_t valid_streak = 0u;    // hold 中连续有效帧数（恢复迟滞）
    uint64_t hold_frames = 0ull;   // enter/recover 时：本次 hold 的帧数
    uint64_t hold_ms = 0ull;       // enter/recover 时：本次 hold 已持续 ms
};

struct ConsumerCounters {
    uint64_t holds = 0ull;
    uint64_t hold_frames = 0ull;
    uint64_t hold_ms_total = 0ull;
    uint64_t hold_ms_max = 0ull;
    uint64_t data_invalid_frames = 0ull;
    uint64_t colour_only_frames = 0ull;
    uint64_t camera_fallback_frames = 0ull;
    uint64_t camera_switch_holds = 0ull;
    uint64_t mv_zero_frames = 0ull;
    uint64_t mv_frozen_frames = 0ull;
    uint64_t exec_fail_frames = 0ull;
    uint64_t output_degenerate_frames = 0ull;
    uint64_t recoveries = 0ull;
};

class ConsumerDataHold {
public:
    void reset() { *this = ConsumerDataHold{}; }

    ConsumerStep step(const ConsumerObservation& o, const ConsumerDataHoldConfig& c) {
        ConsumerStep st{};
        if (!c.enabled) {
            st.hold_1x = false;
            return st;
        }
        if (!o.publication) {
            // 停发（starve/菜单无 publication）不改变 hold 状态；是否 1X 由 starve 路径决定。
            st.hold_active = holding_;
            st.hold_1x = false;
            st.reason = hold_reason_;
            st.valid_streak = valid_streak_;
            return st;
        }

        // 相机来源切换边沿：切换后 N 个 full 帧走 hold（避免 real/fallback 投影混用）。
        if (o.camera_known) {
            if (!cam_known_) {
                cam_known_ = true;
                cam_prev_ = o.camera_fallback;
                cam_edge_left_ = 0u;
            } else if (o.camera_fallback != cam_prev_) {
                cam_prev_ = o.camera_fallback;
                if (c.camera_edge_hold_frames != 0u) {
                    cam_edge_left_ = c.camera_edge_hold_frames;
                }
                ++cnt_.camera_switch_holds;
            }
        }
        if (o.camera_fallback) { ++cnt_.camera_fallback_frames; }

        // 内容观测（只在非 colour-only / 非 data-invalid 的 full publication 上计）。
        bool content_invalid = false;
        uint32_t content_reason = kOk;
        if (!o.colour_only && !o.data_invalid) {
            if (o.mv_all_zero) {
                ++mv_zero_streak_; ++cnt_.mv_zero_frames;
                if (c.mv_zero_limit != 0u && mv_zero_streak_ >= c.mv_zero_limit) {
                    content_invalid = true; content_reason = kMvZeroFrozen;
                }
            } else {
                mv_zero_streak_ = 0u;
            }
            if (o.mv_same_as_prev) {
                ++mv_same_streak_; ++cnt_.mv_frozen_frames;
                if (c.mv_frozen_limit != 0u && mv_same_streak_ >= c.mv_frozen_limit) {
                    content_invalid = true;
                    if (content_reason == kOk) { content_reason = kMvFrozen; }
                }
            } else {
                mv_same_streak_ = 0u;
            }
        } else {
            mv_zero_streak_ = 0u;
            mv_same_streak_ = 0u;
        }

        if (o.execute_failed) { ++cnt_.exec_fail_frames; }
        if (o.output_degenerate) { ++cnt_.output_degenerate_frames; }

        const bool cam_edge = (cam_edge_left_ > 0u) && !o.colour_only && !o.data_invalid;
        if (cam_edge && cam_edge_left_ > 0u) { --cam_edge_left_; }

        const bool invalid = o.colour_only || o.data_invalid || content_invalid ||
                             o.execute_failed || o.output_degenerate || cam_edge;
        uint32_t reason = o.reason;
        if (reason == kOk) {
            if (o.colour_only)            { reason = kColourOnly; }
            else if (o.data_invalid)      { reason = kMvStale; }
            else if (content_invalid)     { reason = content_reason; }
            else if (o.execute_failed)    { reason = kExecuteFail; }
            else if (o.output_degenerate) { reason = kOutputDegenerate; }
            else if (cam_edge)            { reason = kCameraSwitch; }
        }

        if (invalid) {
            if (o.colour_only)   { ++cnt_.colour_only_frames; }
            if (o.data_invalid)  { ++cnt_.data_invalid_frames; }
            if (!holding_) {
                holding_ = true;
                hold_reason_ = reason;
                hold_start_ms_ = o.now_ms;
                hold_frames_ = 0ull;
                ++cnt_.holds;
                st.enter_hold = true;
            }
            ++hold_frames_;
            ++cnt_.hold_frames;
            const uint64_t dur = (o.now_ms >= hold_start_ms_) ? (o.now_ms - hold_start_ms_) : 0ull;
            if (dur > cnt_.hold_ms_max) { cnt_.hold_ms_max = dur; }
            valid_streak_ = 0u;
            st.hold_1x = true;
            st.hold_active = true;
            st.reason = hold_reason_;
            st.valid_streak = 0u;
            st.hold_frames = hold_frames_;
            st.hold_ms = dur;
            return st;
        }

        // 有效 full publication
        if (!holding_) {
            valid_streak_ = 0u;
            st.hold_active = false;
            st.hold_1x = false;
            st.reason = kOk;
            return st;
        }
        ++valid_streak_;
        st.reason = hold_reason_;
        st.valid_streak = valid_streak_;
        const uint64_t dur = (o.now_ms >= hold_start_ms_) ? (o.now_ms - hold_start_ms_) : 0ull;
        if (valid_streak_ >= c.recover_valid_frames) {
            st.recover = true;
            st.hold_1x = false;
            st.hold_active = false;
            st.hold_frames = hold_frames_;
            st.hold_ms = dur;
            if (dur > cnt_.hold_ms_max) { cnt_.hold_ms_max = dur; }
            cnt_.hold_ms_total += dur;
            ++cnt_.recoveries;
            holding_ = false;
            hold_reason_ = kOk;
            hold_frames_ = 0ull;
            valid_streak_ = 0u;
            return st;
        }
        // 迟滞中：仍按 1X hold，直到连续 N 帧有效。
        ++hold_frames_;
        ++cnt_.hold_frames;
        if (dur > cnt_.hold_ms_max) { cnt_.hold_ms_max = dur; }
        st.hold_1x = true;
        st.hold_active = true;
        st.hold_frames = hold_frames_;
        st.hold_ms = dur;
        return st;
    }

    bool holding() const { return holding_; }
    uint32_t hold_reason() const { return hold_reason_; }
    uint64_t hold_frames() const { return hold_frames_; }
    uint64_t hold_start_ms() const { return hold_start_ms_; }
    uint32_t valid_streak() const { return valid_streak_; }
    const ConsumerCounters& counters() const { return cnt_; }

private:
    bool     holding_ = false;
    uint32_t hold_reason_ = kOk;
    uint64_t hold_start_ms_ = 0ull;
    uint64_t hold_frames_ = 0ull;
    uint32_t valid_streak_ = 0u;
    uint32_t mv_zero_streak_ = 0u;
    uint32_t mv_same_streak_ = 0u;
    bool     cam_known_ = false;
    bool     cam_prev_ = false;
    uint32_t cam_edge_left_ = 0u;
    ConsumerCounters cnt_{};
};

}  // namespace mgpu::fg::data
