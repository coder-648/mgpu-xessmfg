// ============================================================================
//  mgpu_xessmfg / runtime / gpu_timer.h
//
//  极简 GPU 分段计时（2026-12-11）：每帧在命令列表里打若干 timestamp，
//  4 帧环形读回缓冲，**读两帧前**的结果（GPU 早已完成，不会 stall）。
//  用法：
//      gt.begin_frame();
//      gt.stamp(cl);            // 起点
//      ...pass...
//      gt.stamp(cl);            // 终点（相邻两个 stamp 之间 = 一段）
//      ...
//      gt.resolve(cl);          // list close 之前
//      // 每秒一次：
//      double ms[16]; uint32_t n;
//      if (gt.collect(ms, &n)) { 打印 ms[0..n-1] }
// ============================================================================
#pragma once
#ifdef _WIN32
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <cstdio>

namespace mgpu::host {

struct GpuTimer {
    static constexpr uint32_t kMaxTs = 16;     // 每帧最多 16 个 timestamp
    static constexpr uint32_t kRing  = 4;

    Microsoft::WRL::ComPtr<ID3D12QueryHeap>  heap;
    Microsoft::WRL::ComPtr<ID3D12Resource>   rb[kRing];
    void*                                    rb_ptr[kRing] = {};
    uint64_t keys[kRing] = {};   // ★ 逐帧关联键（frame_key / slot<<32|published）
    uint64_t freq = 0;
    uint32_t frame = 0;
    uint32_t n = 0;
    bool     ready = false;
    bool     have_last = false;

    bool init(ID3D12Device* dev, ID3D12CommandQueue* q) {
        if (ready || dev == nullptr || q == nullptr) { return ready; }
        if (FAILED(q->GetTimestampFrequency(&freq)) || freq == 0ull) { return false; }
        D3D12_QUERY_HEAP_DESC hd{};
        hd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        hd.Count = kMaxTs * kRing;
        if (FAILED(dev->CreateQueryHeap(&hd, IID_PPV_ARGS(&heap)))) { return false; }
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = static_cast<UINT64>(kMaxTs) * kRing * 8ull;
        bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
        bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        hp.CreationNodeMask = 1; hp.VisibleNodeMask = 1;
        for (uint32_t i = 0; i < kRing; ++i) {
            if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                    D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb[i])))) {
                return false;
            }
            const D3D12_RANGE full{ 0, static_cast<SIZE_T>(bd.Width) };
            if (FAILED(rb[i]->Map(0, &full, &rb_ptr[i]))) { return false; }
        }
        ready = true;
        return true;
    }

    void begin_frame() { n = 0; }

    void stamp(ID3D12GraphicsCommandList* cl) {
        if (!ready || cl == nullptr || n >= kMaxTs) { return; }
        cl->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, frame * kMaxTs + n);
        ++n;
    }

    void resolve(ID3D12GraphicsCommandList* cl) { resolve(cl, 0ull); }
    void resolve(ID3D12GraphicsCommandList* cl, uint64_t key) {
        if (!ready || cl == nullptr || n == 0u) { return; }
        keys[frame] = key;
        cl->ResolveQueryData(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                             frame * kMaxTs, n, rb[frame].Get(), 0);
        frame = (frame + 1u) % kRing;
    }

    // 读 **两帧前** 的那张：ms[i] = ts[i+1]-ts[i]
    // out_key/out_raw 可空；out_raw 需至少 kMaxTs 个 uint64（返回原始 GPU 时间戳，用于同卡跨队列对账）
    bool collect_ex(double* out_ms, uint32_t* out_n, uint64_t* out_key, uint64_t* out_raw) {
        if (!ready || out_ms == nullptr || out_n == nullptr) { return false; }
        const uint32_t idx = (frame + kRing - 2u) % kRing;   // 已完成的帧
        const uint64_t* t = static_cast<const uint64_t*>(rb_ptr[idx]);
        if (t == nullptr || t[0] == 0ull) { return false; }
        if (out_key != nullptr) { *out_key = keys[idx]; }
        uint32_t cnt = 0;
        for (uint32_t i = 0; i + 1u < kMaxTs; ++i) {
            if (t[i + 1u] == 0ull || t[i + 1u] < t[i]) { break; }
            out_ms[cnt] = static_cast<double>(t[i + 1u] - t[i]) * 1000.0 /
                          static_cast<double>(freq);
            ++cnt;
        }
        if (cnt == 0u) { return false; }
        if (out_raw != nullptr) {
            for (uint32_t i = 0; i <= cnt && i < kMaxTs; ++i) { out_raw[i] = t[i]; }
        }
        *out_n = cnt;
        return true;
    }

    bool collect(double* out_ms, uint32_t* out_n) {
        return collect_ex(out_ms, out_n, nullptr, nullptr);
    }
};

}  // namespace mgpu::host
#endif  // _WIN32
