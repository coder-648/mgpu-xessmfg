// ============================================================================
//  mgpu_xessmfg / transport / df_consumer.h  （Windows 专用，自有实现）
//
//  读取**验证版 transport**（xess_mfg_producer / SharedControl 协议）：
//  在 `Local\mgpu_df_mailbox_v1` 上 OpenExistingHeapFromFileMapping，按 producer 的
//  streams 布局放置 MV/depth 的**只读视图**，取最新 `frames[].pub_seq`（ready）作为一帧，
//  相机由 FrameShared 的 view_to_clip/fov/near/far 分解得到。与 MvDepthRingConsumer 同接口。
// ============================================================================
#pragma once
#ifdef _WIN32
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <vector>
#include "mgpu_shared.h"
#include "mgpu/proto/camera.h"
#include "mgpu/transport/pair_source.h"

namespace mgpu::fg {

class DfConsumer : public IPairSource {
public:
    bool init(ID3D12Device* device, const wchar_t* name = nullptr);
    void shutdown();

    bool acquire(uint32_t& out_slot, uint64_t& out_seq, uint32_t& out_frame_id);
    void ack(uint64_t seq) override;
    PairHit pair(const PairQuery& q) const override;

    ID3D12Resource* mv(uint32_t slot) const {
        return (slot < mv_.size()) ? mv_[slot].Get() : nullptr;
    }
    ID3D12Resource* depth(uint32_t slot) const {
        return (slot < depth_.size()) ? depth_[slot].Get() : nullptr;
    }
    CameraFrame camera(uint32_t slot) const;
    uint32_t slots() const { return slots_; }
    uint64_t head() const { return last_; }

    // 跨卡：复制 producer 的 fence 并等该槽 published；把跨卡 MV/depth 拷到本卡本地纹理。
    ID3D12Fence* fence(uint32_t slot) const;
    uint64_t fence_value(uint32_t slot) const;
    bool wait_ready(uint32_t slot) const;
    bool copy_to_local(uint32_t slot, ID3D12GraphicsCommandList* cl);
    ID3D12Resource* mv_local() const { return mv_local_.Get(); }
    ID3D12Resource* depth_local() const { return depth_local_.Get(); }

private:
    bool place_stream(int stream, std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& out);
    bool make_local(DXGI_FORMAT fmt, uint32_t w, uint32_t h,
                    Microsoft::WRL::ComPtr<ID3D12Resource>& out);

    HANDLE                    map_ = nullptr;
    mgpu::SharedControl*      c_ = nullptr;
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12Heap>   heap_;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> mv_, depth_;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Fence>>    fwd_;
    Microsoft::WRL::ComPtr<ID3D12Resource> mv_local_, depth_local_;
    DXGI_FORMAT               mv_fmt_ = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT               depth_fmt_ = DXGI_FORMAT_UNKNOWN;
    uint32_t                  rend_w_ = 0, rend_h_ = 0;
    uint32_t                  slots_ = 0;
    uint64_t                  last_ = 0;
};

}  // namespace mgpu::fg
#endif  // _WIN32
