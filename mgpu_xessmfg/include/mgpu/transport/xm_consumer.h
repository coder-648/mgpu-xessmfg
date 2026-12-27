// ============================================================================
//  mgpu_xessmfg / transport / xm_consumer.h  （Windows，Track B 消费端）
//
//  读自有协议 v1：按名打开 producer 的共享纹理/跨卡 fence；配对(12-bit frame_id)；
//  wait_ready(fence→published) + copy_to_local（D7 唯一接口）；相机由 view_to_clip 分解。
//  接口与 DfConsumer 一致，便于 consumer_main 直接替换。
// ============================================================================
#pragma once
#ifdef _WIN32
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <vector>
#include <mutex>
#include "mgpu/proto/camera.h"
#include "mgpu/transport/pair_source.h"
#include "mgpu/transport/xm_protocol.h"
#include "mgpu/transport/pair_protocol.h"

namespace mgpu::fg {

class XmConsumer : public IPairSource {
public:
    bool init(ID3D12Device* device, const wchar_t* name = nullptr);
    void shutdown();

    // ★ 2026-12-23（76 epoch）：worker 只消费 epoch == 自己的帧；HELLO/READY 写入控制块。
    void set_worker_epoch(uint32_t e) { epoch_ = e; }
    uint32_t worker_epoch() const { return epoch_; }
    void mark_worker_ready(uint32_t e);
    bool acquire(uint32_t& out_slot, uint64_t& out_seq, uint32_t& out_frame_id);
    // ★ 2026-12-19（采集模式）：严格 FIFO（取最旧的未消费 publication，绝不跳帧；无则返回 false 等下一拍）
    bool acquire_fifo(uint32_t& out_slot, uint64_t& out_seq, uint32_t& out_frame_id);
    // 预取用：不要求槽 fence 已完成（Present 前再 wait_ready）。
    // acquire() 会跳过未完成的槽；用它做 pending 会在 due 时“看起来没数据”，
    // 造成 present 比输入少 ~10%（实测 35 vs 39）。
    bool acquire_any(uint32_t& out_slot, uint64_t& out_seq, uint32_t& out_frame_id);
    // 26_CONSUMER_V2 §26.12 `acquire_next()`：**严格 FIFO**（key 递增）。
    // 与 acquire_any(fifo=true) 的差别：这是 v2 的正式接口，不做“取最新”回退，
    // 跳跃量记进 jumped()（v2 的 INV-8：稳态必须是 0）。
    bool acquire_next(uint32_t& out_slot, uint64_t& out_seq, uint32_t& out_frame_id);
    // 26_CONSUMER_V2 §26.12 的 `acquire_next()` 语义（FIFO）：
    //   false（默认）= 取**最新** publication（v1 行为，延迟最低但会跳过中间帧）；
    //   true         = 取**最旧**的未消费 publication（key 递增，跳过数降到 0）。
    // 由 `MGPU_ACQUIRE_FIFO=1` 打开；v1 默认路径完全不变。
    void set_fifo(bool on) { fifo_ = on; }
    bool fifo() const { return fifo_; }
    // 累计“被跳过”的 publication 数（best_key - last_ - 1 之和）。
    // fifo 模式下应停在 0（除会话重置/槽被覆盖之外）。
    uint64_t jumped() const { return jumped_; }
    void ack(uint64_t seq) override;
    PairHit pair(const PairQuery& q) const override;

    ID3D12Resource* mv(uint32_t slot) const {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        return (slot < mv_.size()) ? mv_[slot].Get() : nullptr;
    }
    // 标题提供的 UI 颜色（RGBA8）与干净 HUDless（R10）；没有则为 nullptr。
    ID3D12Resource* ui(uint32_t slot) const {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        return (ui_.empty()) ? nullptr : ui_[slot % ui_.size()].Get();
    }
    // 只有 producer 真的拷贝了 UI（frame flags 带 kFrameHasUi）才可信。
    bool ui_valid(uint32_t slot) const {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        if (c_ == nullptr || ui_.empty() || slot >= xm::kMaxSlots) { return false; }
        return (c_->frames[slot].flags & xm::kFrameHasUi) != 0u;
    }
    ID3D12Resource* hudless(uint32_t slot) const {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        return (dh_.empty()) ? nullptr : dh_[slot % dh_.size()].Get();
    }
    // ---- v4 canonical（13 §13.8）----
    // 本会话是不是"100% + 无损码流 + hudless patch"形态？不是就**直接告知**：
    // 消费端应该停在 1X（不 tag、不插帧），**不**退回纹理槽/降采样解码。
    bool unsupported() const { return unsupported_; }
    uint32_t unsupported_reason() const { return unsupported_reason_; }
    // patch 码流 -> 本地 R10 纹理（v1/v2 main 用；v3/host 有自己的 decode_codec_slot）。
    // 失败返回 false（调用方就不要 tag HUDless，宁可不糊也不喂错）。
    bool decode_patch(uint32_t slot, ID3D12GraphicsCommandList* cl);
    ID3D12Resource* patch_local() const { std::lock_guard<std::recursive_mutex> lk(mu_); return patch_local_.Get(); }
    uint32_t ui_slots() const { std::lock_guard<std::recursive_mutex> lk(mu_); return static_cast<uint32_t>(ui_.size()); }
    uint32_t hudless_slots() const { std::lock_guard<std::recursive_mutex> lk(mu_); return static_cast<uint32_t>(dh_.size()); }

    ID3D12Resource* depth(uint32_t slot) const {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        return (slot < dp_.size()) ? dp_[slot].Get() : nullptr;
    }
    // ★ 2026-12-16（颜色流协议 stream）：第 4 条流（控制槽位 3）的共享 raw buffer 槽。
    ID3D12Resource* colour_slot(uint32_t slot) const {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        if (col_.empty()) { return nullptr; }
        return col_[slot % col_.size()].Get();
    }
    uint32_t colour_slots() const { std::lock_guard<std::recursive_mutex> lk(mu_); return static_cast<uint32_t>(col_.size()); }
    uint32_t colour_lane() const {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        return (c_ != nullptr) ? c_->streams[xm::kStreamHudless].lane : 0u;
    }
    uint32_t colour_width() const {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        return (c_ != nullptr) ? c_->streams[xm::kStreamHudless].width : 0u;
    }
    uint32_t colour_height() const {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        return (c_ != nullptr) ? c_->streams[xm::kStreamHudless].height : 0u;
    }
    uint32_t colour_format() const {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        return (c_ != nullptr) ? c_->streams[xm::kStreamHudless].format : 0u;
    }
    // ★ 2026-12-23（调试）：颜色流在共享映射内的字节偏移/槽大小（定位 stream 颜色全黑用）
    uint64_t colour_offset() const {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        return (c_ != nullptr) ? c_->streams[xm::kStreamHudless].offset : 0ull;
    }
    uint64_t colour_slot_size() const {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        return (c_ != nullptr) ? c_->streams[xm::kStreamHudless].slot_size : 0ull;
    }
    // 颜色流槽（共享 raw buffer，256B 行距）-> 本地纹理（ColourBridge 持有目标纹理）。
    // 内含槽 fence 有界等待（同 copy_to_local 的 20ms 口径）；等不到返回 false。
    //   end_common=true：目标纹理拷完回 COMMON（直写 sink 给 XeFG tag 用）；
    //   false：停在 NON_PIXEL_SHADER_RESOURCE（convert shader 采样用）。
    bool copy_colour_to_tex(uint32_t slot, ID3D12Resource* dst_tex,
                            ID3D12GraphicsCommandList* cl, bool end_common = false);
    // ★ 颜色流：取最新一个"已发布且槽 fence 完成"的槽（不改 last_ 水位；配对仍走原协议）。
    bool peek_latest_ready(uint32_t& out_slot) const;
    ID3D12Resource* mv_local() const { std::lock_guard<std::recursive_mutex> lk(mu_); return mv_local_[0].Get(); }
    ID3D12Resource* depth_local() const { std::lock_guard<std::recursive_mutex> lk(mu_); return depth_local_[0].Get(); }
    // ★ 2026-12-12 对齐 lock_frame：参数就是**槽号**（本地纹理每槽一份）。
    ID3D12Resource* mv_local_at(uint32_t slot) const {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        return (slot < xm::kMaxSlots) ? mv_local_[slot].Get() : nullptr;
    }
    ID3D12Resource* depth_local_at(uint32_t slot) const {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        return (slot < xm::kMaxSlots) ? depth_local_[slot].Get() : nullptr;
    }
    CameraFrame camera(uint32_t slot) const;

    uint32_t slots() const { std::lock_guard<std::recursive_mutex> lk(mu_); return slots_; }
    uint64_t head() const { std::lock_guard<std::recursive_mutex> lk(mu_); return last_; }
    // P1-7：本次 consumer 写入的会话 token（producer 据此判断“新会话”）。
    uint64_t session() const { return session_; }
    // ★ 2026-12-16（配对协议版本化）：消费者选择配对协议并把水位反馈给生产者。
    void pair_select(const mgpu_pair_proto::PairProtocolSpec& spec);
    void pair_update_watermark(uint64_t key, uint32_t seq12, uint32_t ms12, bool reanchor);
    const mgpu_pair_proto::PairProtocolSpec& pair_spec() const { return pair_spec_; }
    uint32_t pair_proto_effective() const { return pair_spec_.protocol; }
    uint32_t pair_flags_effective() const { return pair_spec_.flags; }
    uint32_t pair_producer_caps() const { std::lock_guard<std::recursive_mutex> lk(mu_); return (c_ != nullptr) ? c_->pair_proto_caps : 0u; }

    ID3D12Fence* fence(uint32_t slot) const;
    uint64_t fence_value(uint32_t slot) const;
    uint64_t frame_qpc_ms(uint32_t slot) const {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        return (c_ != nullptr && slot < xm::kMaxSlots) ? c_->frames[slot].qpc_ms : 0ull;
    }
    uint64_t frame_qpc_us(uint32_t slot) const {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        return (c_ != nullptr && slot < xm::kMaxSlots) ? c_->frames[slot].qpc_us : 0ull;
    }
    bool frame_meta(uint32_t slot, xm::XmFrameShared* out) const {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        if (c_ == nullptr || slot >= xm::kMaxSlots || out == nullptr) { return false; }
        *out = c_->frames[slot];
        return true;
    }
    // 按 publication key 取真实 QPC 微秒（用于“相邻 publication 真实间隔”）
    uint64_t frame_qpc_us_by_key(uint64_t key) const {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        if (c_ == nullptr || slots_ == 0u) { return 0ull; }
        const uint32_t s = static_cast<uint32_t>(key % slots_);
        if (s >= xm::kMaxSlots) { return 0ull; }
        return (c_->frames[s].frame_key == key) ? c_->frames[s].qpc_us : 0ull;
    }
    // producer 累计发布数（输入速率用它做差分，不依赖我们自己的 acquire 频率）
    uint64_t published() const {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        return (c_ != nullptr) ? c_->frames_published : 0ull;
    }
    uint64_t max_key() const { std::lock_guard<std::recursive_mutex> lk(mu_); return max_key_; }
    uint32_t generation() const { std::lock_guard<std::recursive_mutex> lk(mu_); return gen_; }
    const char* data_name() const {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        return (anchor_ != nullptr) ? anchor_->data_name : "?";
    }
    bool wait_ready(uint32_t slot) const;
    // ★ L5：`parity` 选本地 MV/Depth 的双缓冲格（预取写另一格）
    bool copy_to_local(uint32_t slot, ID3D12GraphicsCommandList* cl, uint32_t parity = 0u);
    // §27.7 该流是否走「无损码流（buffer）」而不是像素槽（texture）
    bool stream_codec(uint32_t stream) const {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        return (c_ != nullptr && stream < xm::kMaxStreams && c_->streams[stream].codec != 0u);
    }
    uint32_t stream_lane(uint32_t stream) const {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        return (c_ != nullptr && stream < xm::kMaxStreams) ? c_->streams[stream].lane : 0u;
    }
    // 槽资源本身（codec 时是 BUFFER；否则是 TEXTURE2D）
    ID3D12Resource* slot_mv(uint32_t s) const { std::lock_guard<std::recursive_mutex> lk(mu_); return (s < mv_.size()) ? mv_[s].Get() : nullptr; }
    ID3D12Resource* slot_depth(uint32_t s) const { std::lock_guard<std::recursive_mutex> lk(mu_); return (s < dp_.size()) ? dp_[s].Get() : nullptr; }
    // 流的逻辑宽高（码流时槽本身是 BUFFER，不能拿 GetDesc() 当尺寸）
    uint32_t stream_width(uint32_t stream) const {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        return (c_ != nullptr && stream < xm::kMaxStreams) ? c_->streams[stream].width : 0u;
    }
    uint32_t stream_height(uint32_t stream) const {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        return (c_ != nullptr && stream < xm::kMaxStreams) ? c_->streams[stream].height : 0u;
    }
    // 档位切换：producer 通过 anchor 的 generation 宣告新数据映射；这里重开。
    bool poll_reinit(ID3D12Device* device);
    // ★ 2026-12-27（85 §20.5）：producer adopt 会重建槽共享 fence 并更新 XmControl.fence_forward[]；
    //   consumer attach 时先打开的是旧 fence 句柄 → ACTIVE 前等该句柄变化后重开一次 ring（shutdown+init）。
    uint64_t fence_forward0() const { return (c_ != nullptr) ? c_->fence_forward[0] : 0ull; }
    // init 时记下的 fence_forward[0]：producer adopt 重建槽 fence 后 ctl 值会变
    bool fence_forward_changed() const { return (c_ != nullptr) && (c_->fence_forward[0] != fwd0_at_init_); }
    // ★ 2026-12-27（85 §20.5 性能）：producer adopt 重建槽共享 fence 后，只重开 fence 句柄，
    //   不销毁/重建槽资源（完整 shutdown+init 实测在热备 ACTIVE 首帧引入 ~280ms 停顿）。
    //   失败返回 false（调用方可回退 shutdown+init）。
    bool refresh_fences();
    uint64_t fwd0_at_init_ = 0ull;

    // §27.16 方案A：把「池纹理」以共享句柄形式交给生产者，生产者直接把 MV/Depth
    //   拷进池；消费者因此**零拷贝**，且 tag 给 XeFG 的仍是它认可的池资源。
    //   失败返回 false（则回退到"生产者写槽 + 消费者拷贝"的老路径）。
    bool publish_pools(ID3D12Device* device, ID3D12Resource* const* mv, ID3D12Resource* const* dp,
                       uint32_t count, uint32_t w, uint32_t h);
    uint32_t pool_count() const { std::lock_guard<std::recursive_mutex> lk(mu_); return (c_ != nullptr) ? c_->pool_count : 0u; }
    // 生产者是否已经把该池填到了 seq（相等 -> 可直接用，无需拷贝）
    uint64_t pool_filled(uint32_t i) const {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        return (c_ != nullptr && i < xm::kMaxPools) ? c_->pool_filled_seq[i] : 0ull;
    }

private:
    // ★ 2026-12-26（复现台 in-proc canvas 重建后 worker 随机 0xC0000005）：跨线程安全 ——
    //   pf worker 在 host_maybe_reinit_ring 里 poll_reinit（shutdown+init：Unmap/重映射 c_、
    //   anchor_、槽向量 fwd_/mv_/...）时，呈现主线程（stage_present/stage_window）与 fence 探针
    //   线程仍在读 c_/fwd_ → Use-After-Unmap。所有公开方法统一拿这把递归锁（无竞争 ~ns 级）。
    mutable std::recursive_mutex mu_;
    bool open_slots();
    bool make_local(DXGI_FORMAT fmt, uint32_t w, uint32_t h,
                    Microsoft::WRL::ComPtr<ID3D12Resource>& out);

    HANDLE                        map_ = nullptr;
    HANDLE                        anchor_map_ = nullptr;
    xm::XmAnchor*                 anchor_ = nullptr;
    uint32_t                      gen_ = 0;
    char                          cur_name_[96]{};
    Microsoft::WRL::ComPtr<ID3D12Heap> heap_;
    xm::XmControl*                c_ = nullptr;
    ID3D12Device*                 dev_ = nullptr;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> mv_, dp_;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Fence>>    fwd_;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> ui_, dh_;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> col_;   // ★ 颜色流（raw buffer 槽）
    // ★ 2026-12-12 对齐 lock_frame（g_mv_local[slot] / g_depth_local[slot]）：
    //   本地解码目标**每槽一份**，不再是"奇偶 4 格环"。
    //   奇偶环 + 预取会让"解码写哪一格"和"tag 读哪一格"随批次漂移 ⇒ MV/Depth
    //   读到空纹理（真机：cur.mv/cur.dp 全 0，XeFG 退化成复制）。
    Microsoft::WRL::ComPtr<ID3D12Resource> mv_local_[xm::kMaxSlots], depth_local_[xm::kMaxSlots];
    Microsoft::WRL::ComPtr<ID3D12Resource> patch_local_;   // 解码后的 patch（R10，输出尺寸）
    bool                          unsupported_ = false;    // v4：本会话不满足 canonical
    uint32_t                      unsupported_reason_ = 0;
    DXGI_FORMAT                   mvf_ = DXGI_FORMAT_UNKNOWN, df_ = DXGI_FORMAT_UNKNOWN;
    uint32_t                      rend_w_ = 0, rend_h_ = 0;
    uint32_t                      slots_ = 0;
    uint64_t                      session_ = 0;   // 我们写入的 consumer_session
    mgpu_pair_proto::PairProtocolSpec pair_spec_{};
    mutable uint64_t              last_ = 0;
    mutable uint64_t              max_key_ = 0;
    uint32_t                      epoch_ = 0u;    // ★ 2026-12-23（76）：本 worker 服务的 epoch（0=旧路径不过滤）
    bool                          worker_ready_ = false;   // ★ 76：mark_worker_ready 调用过（poll_reinit 后重写）
    bool frame_epoch_ok(const xm::XmFrameShared& fr) const {
        return (epoch_ == 0u) || (fr.epoch == epoch_);
    }
    bool                          fifo_ = false;     // MGPU_ACQUIRE_FIFO（默认关 = v1）
    mutable uint64_t              jumped_ = 0;       // 被跳过的 publication 累计
};

}  // namespace mgpu::fg
#endif  // _WIN32
