// ============================================================================
//  mgpu_xessmfg / runtime / producer_loader.h   （可移植声明；实现仅 _WIN32）
//
//  fakerFG.dll 里的 **producer 加载器**（12.6 方案 A）：
//    LoadLibrary(xess_mfg_producer.dll) → GetProcAddress("MgpuProducerGetApi")
//    → 版本/字段校验 → api->start(fg_api_table()) → 日志 `producer api vX loaded`
//
//  之后 fakerFG 只在 Present（标题已提交命令列表）那一刻调 present()；
//  数据面（槽/拷贝/fence/marker/限帧）全在 producer 里，fakerFG 不再持有它。
//
//  `MGPU_LEGACY_MVRING=1` 时整体退回旧的 MvDepthRing 路径（回退开关，G1 后删除）。
// ============================================================================
#pragma once
#include <cstdint>

namespace mgpu::fg {

class ProducerLoader {
public:
    // 幂等；失败后冷却 2s 再重试（避免每帧 LoadLibrary，但允许 game 启动次序导致的瞬时失败恢复）。
    bool ensure_loaded();

    // DXGI 工厂收到 `CreateSwapChainFor*` 的 pDevice（D3D12 下就是标题的
    // ID3D12CommandQueue）。producer 的 present()/frame_begin() 需要它来 Signal
    // frame fence —— 没有它就无法保证“MV/depth 已提交完成”，只能拒绝发布。
    void capture_queue(void* queue);

    // Present 通知：默认传捕获到的游戏队列（见 capture_queue）。
    void present(void* queue);

    // ★ v7：Present 时在最终后缓冲上盖 marker（须在真实 Present 之前调用；传 IDXGISwapChain*）。
    void present_marker(void* swapchain);

    // ★ 2026-12-22（stream 颜色后置）：真实 Present 返回后通知 producer（可选导出
    //   MgpuProducerPostPresent；老 DLL 不存在时无操作）。用于在 limiter 等待期间异步完成颜色传输。
    void post_present(void* swapchain);

    // 游戏侧 FG 门控（slDLSSGSetOptions / provider 关闭）→ DfSync.fg_enabled。
    void set_game_fg(int enabled);

    // 帧首标记（P2-5/P2-6 时间戳用；需要 ECL 观察者，暂由调用方决定是否启用）。
    void frame_begin(void* queue);

    void shutdown();

    bool     loaded() const { return started_; }
    bool     attempted() const { return attempted_; }
    uint32_t version() const { return version_; }
    // "legacy" | "not_loaded" | "loaded" | "failed"
    const char* state() const;

private:
    void*    dll_ = nullptr;
    void*    api_ = nullptr;
    void*    post_fn_ = nullptr;    // 可选 MgpuProducerPostPresent
    void*    queue_ = nullptr;      // 标题的 ID3D12CommandQueue（AddRef 持有）
    uint32_t version_ = 0;
    bool     attempted_ = false;
    bool     started_ = false;
    uint64_t next_attempt_ms_ = 0;  // 失败重试冷却
    void*    start_mu_ = nullptr;   // ★ 多别名 fakerFG：本进程只允许一份模块 api->start
    bool     start_owner_ = false;
};

ProducerLoader& producer_loader();

}  // namespace mgpu::fg
