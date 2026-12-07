// ============================================================================
//  mgpu_xessmfg / metrics / gpu_timer.h  （Windows 专用，header-only）
//
//  在命令列表上用 timestamp query 夹住一段 GPU 工作（如本地拷贝+tag），
//  Resolve 到 readback buffer，CPU 侧 best-effort 读取上一帧的 GPU 时长(µs)。
//  用于 §10.3 的 copy/tag GPU 时间量化。
// ============================================================================
#pragma once
#ifdef _WIN32
#include <d3d12.h>
#include <wrl/client.h>

namespace mgpu::fg {

class GpuTimer {
public:
    bool init(ID3D12Device* dev, ID3D12CommandQueue* queue) {
        if (dev == nullptr || queue == nullptr) { return false; }
        D3D12_QUERY_HEAP_DESC qh{};
        qh.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        qh.Count = kFrames * 2u;
        if (FAILED(dev->CreateQueryHeap(&qh, IID_PPV_ARGS(&heap_)))) { return false; }
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = static_cast<UINT64>(kFrames) * 2u * sizeof(UINT64);
        bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                IID_PPV_ARGS(&buf_)))) {
            return false;
        }
        queue->GetTimestampFrequency(&freq_);
        return freq_ != 0;
    }

    // 在 list 上开始/结束一段 GPU 计时，并 Resolve 到 readback。
    void begin(ID3D12GraphicsCommandList* cl) {
        if (!heap_) { return; }
        idx_ = (frame_ % kFrames) * 2u;
        cl->EndQuery(heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, idx_);
    }
    void end(ID3D12GraphicsCommandList* cl) {
        if (!heap_) { return; }
        cl->EndQuery(heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, idx_ + 1u);
        cl->ResolveQueryData(heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, idx_, 2u, buf_.Get(),
                             static_cast<UINT64>(idx_) * sizeof(UINT64));
        cur_ = frame_ % kFrames;
        ++frame_;
    }

    // best-effort 读取“上上帧”的 GPU 时长（µs）；未就绪返回 0。
    uint32_t read_prev_us() {
        if (!buf_ || frame_ < 2u || freq_ == 0) { return 0; }
        const uint32_t slot = (frame_ + kFrames - 2u) % kFrames;
        UINT64* p = nullptr;
        D3D12_RANGE rg{ static_cast<SIZE_T>(slot) * 2u * sizeof(UINT64),
                        static_cast<SIZE_T>(slot + 1u) * 2u * sizeof(UINT64) };
        if (FAILED(buf_->Map(0, &rg, reinterpret_cast<void**>(&p))) || p == nullptr) { return 0; }
        const UINT64 a = p[slot * 2u], b = p[slot * 2u + 1u];
        buf_->Unmap(0, nullptr);
        if (b <= a) { return 0; }
        return static_cast<uint32_t>((b - a) * 1000000ull / freq_);
    }

private:
    static constexpr uint32_t kFrames = 4;
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> heap_;
    Microsoft::WRL::ComPtr<ID3D12Resource>  buf_;
    UINT64   freq_ = 0;
    uint32_t frame_ = 0, idx_ = 0, cur_ = 0;
};

}  // namespace mgpu::fg
#endif  // _WIN32
