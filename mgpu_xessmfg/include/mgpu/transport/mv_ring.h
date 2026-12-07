// ============================================================================
//  mgpu_xessmfg / transport / mv_ring.h
//
//  MV/depth 的**跨进程共享环**（自有实现）：
//   · MvRingShared 是纯 POD 元数据（放共享内存，生产/消费两端同一布局）。
//   · MvDepthRingPublisher（Windows）负责：建 N 槽共享纹理(MV+depth)、
//     每帧把游戏 MV/depth CopyResource 进槽、写元数据(head/ready/fence)、导出共享句柄。
//  colour 仍走 WGC，不在此环内。
// ============================================================================
#pragma once
#include <cstdint>
#include "mgpu/transport/pair_source.h"
#include "mgpu/proto/camera.h"

namespace mgpu::fg {

inline constexpr uint32_t kMvRingMaxSlots = 16u;
inline constexpr uint64_t kMvRingMagic    = 0x4D565247ull;   // 'MVRG'

// 每槽元数据（POD，跨进程共享）。
struct MvSlotMeta {
    uint32_t ready    = 0;   // 1 = 消费者可读
    uint32_t frame_id = 0;   // marker 12-bit
    uint64_t seq      = 0;   // 发布序号
    uint64_t qpc_ms   = 0;
    uint64_t fence    = 0;   // 该槽拷贝完成时的 fence 值
    CameraFrame camera;      // 本帧相机常量（供消费侧构造 FG 帧常量）
};

// 共享内存头（POD）。
struct MvRingShared {
    uint64_t    magic   = kMvRingMagic;
    uint32_t    slots   = 0;
    uint32_t    width   = 0;
    uint32_t    height  = 0;
    uint32_t    mv_fmt  = 0;   // DXGI_FORMAT
    uint32_t    depth_fmt = 0; // DXGI_FORMAT
    uint32_t    _pad    = 0;
    uint64_t    head    = 0;   // 最新发布的 seq（release）
    uint64_t    acked   = 0;   // 消费者已处理到的 seq
    MvSlotMeta  slot[kMvRingMaxSlots];
};

// 纯逻辑：下一发布槽（round-robin）；consumer 用 seq 对应槽号 = seq % slots。
inline uint32_t mv_slot_for_seq(uint64_t seq, uint32_t slots) {
    return slots ? static_cast<uint32_t>(seq % slots) : 0u;
}

}  // namespace mgpu::fg

// ============================================================================
//  Windows 发布器（共享纹理 + 拷贝 + 共享内存元数据）。
// ============================================================================
#ifdef _WIN32
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <vector>

namespace mgpu::fg {

class MvDepthRingPublisher {
public:
    bool init(ID3D12Device* device, uint32_t slots, uint32_t width, uint32_t height,
              DXGI_FORMAT mv_fmt, DXGI_FORMAT depth_fmt, const wchar_t* name);
    void shutdown();

    // 在 cl 上记录 MV/depth 到槽 slot 的拷贝；写元数据；fence/fence_value 由调用方在
    // ExecuteCommandLists 后 Signal（本函数只把值写进元数据）。
    // 返回槽号；失败 -1。
    int publish(ID3D12GraphicsCommandList* cl, uint64_t qpc_ms, uint32_t frame_id,
                ID3D12Resource* mv, ID3D12Resource* depth, uint64_t fence_value);

    // 推进消费者水位（ack）。
    void ack(uint64_t seq);

    MvRingShared* shared() const { return meta_; }
    HANDLE shared_handle() const { return meta_handle_; }
    HANDLE mv_handle(uint32_t slot) const { return (slot < mv_h_.size()) ? mv_h_[slot] : nullptr; }
    HANDLE depth_handle(uint32_t slot) const { return (slot < depth_h_.size()) ? depth_h_[slot] : nullptr; }

private:
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> mv_, depth_;
    std::vector<HANDLE> mv_h_, depth_h_;
    HANDLE meta_handle_ = nullptr;
    MvRingShared* meta_ = nullptr;
    uint32_t slots_ = 0u;
    uint32_t cursor_ = 0u;
    uint64_t seq_ = 1u;
};

// ---------------------------------------------------------------------------
//  消费者端：按名打开 publisher 的共享元数据/纹理，按 seq 取最新帧，ack 推进水位。
//  命名约定：元数据映射 = name；纹理 = name + L"_mv<i>" / L"_depth<i>"。
// ---------------------------------------------------------------------------
class MvDepthRingConsumer : public IPairSource {
public:
    bool init(ID3D12Device* device, const wchar_t* name);
    void shutdown();

    uint64_t head() const { return meta_ ? meta_->head : 0ull; }

    // 取最新未消费的 ready 帧；成功则 out_slot / out_seq / out_frame_id 有效。
    bool acquire(uint32_t& out_slot, uint64_t& out_seq, uint32_t& out_frame_id);

    // IPairSource：按 frame_id(+qpc 窗) 配对；返回槽/seq。/ 推进水位。
    PairHit pair(const PairQuery& q) const override;
    void    ack(uint64_t seq) override;

    ID3D12Resource* mv(uint32_t slot) const { return (slot < mv_.size()) ? mv_[slot].Get() : nullptr; }
    ID3D12Resource* depth(uint32_t slot) const { return (slot < depth_.size()) ? depth_[slot].Get() : nullptr; }
    CameraFrame camera(uint32_t slot) const {
        return (meta_ && slot < slots_) ? meta_->slot[slot].camera : CameraFrame{};
    }
    uint32_t slots() const { return slots_; }

private:
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> mv_, depth_;
    std::vector<HANDLE> mv_open_, depth_open_;
    HANDLE meta_handle_ = nullptr;
    MvRingShared* meta_ = nullptr;
    uint32_t slots_ = 0u;
    uint64_t last_taken_ = 0u;
};

}  // namespace mgpu::fg
#endif  // _WIN32
