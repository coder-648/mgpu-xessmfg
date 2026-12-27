// ============================================================================
//  mgpu_xessmfg / transport / wgc_capture.h   （Windows 专用，自有实现）
//
//  ICaptureSource 的 Windows 实现：用 Windows.Graphics.Capture(WGC) 抓游戏窗口，
//  每帧：取 Frame → 颜色拷进内部环纹理 → 读左上角 marker patch 解码 frame_id/qpc_ms。
//
//  ⚠ 仅 _WIN32 有效；需要 Windows SDK 的 C++/WinRT 头。CMake 里作为独立 WIN32 目标，
//     不进入 Linux 构建；`WgcCapture` 不能在 Linux 单测，编排层用 FakeCaptureSource 测。
//
//  标记 patch 约定：颜色帧左上角 kMarkerRect(4x4) 区域，第一像素 4 字节即 marker 的
//  marker_encode() 的小端字节序（生产者按此盖，消费者按此读）。
// ============================================================================
#pragma once
#include "mgpu/transport/capture_source.h"

#ifdef _WIN32
#include <windows.h>
#include <d3d11.h>
#include <memory>

namespace mgpu::fg {

struct MarkerRect { uint32_t x, y, w, h; };
inline constexpr MarkerRect kMarkerRect{ 0u, 0u, 4u, 4u };

class WgcCapture : public ICaptureSource {
public:
    WgcCapture();
    ~WgcCapture() override;
    WgcCapture(const WgcCapture&) = delete;
    WgcCapture& operator=(const WgcCapture&) = delete;

    // 初始化：用 device 建 frame pool / 颜色环纹理 / marker staging。
    bool init(HWND hwnd, ID3D11Device* device, uint32_t buffers = 4u);
    void shutdown();

    // 取下一帧；无帧返回 false。out.native 指内部环纹理（在下一次覆盖前有效）。
    bool next(FrameArrival& out) override;

    // ★ 2026-12-12 性能：**只取最新一帧**，并且**只做一次 4K 拷贝**。
    //   原因（真机实测）：`drain_game` 一轮最多调 `next()` 4 次，而每次
    //   `next()` 都要把 WGC 表面 `CopyResource` 一整张 4K（BGRA8 33MB）。
    //   `loop: dr` 峰值 8~9ms 全部来自这里；而 k=4 的批其实**只需要 1 帧颜色**。
    //   本函数把帧池抽干（每帧都要 Close，否则 WGC 会卡住），但只把**最后一帧**
    //   拷进环纹理 ⇒ 拷贝次数 4 → 1。
    bool next_latest(FrameArrival& out);

    // ★ 2026-12-19 P2（lock_frame 式输入队列）：把 WGC 池里所有可取的帧 drain 出来，
    //   按 marker 身份去重（WGC 合法重复交付）后**最旧优先**返回队列头。
    //   队列深度 ratchet（默认 2→3，只有即将丢真实帧的溢出才升档），
    //   借用帧沿用 live/drain_before_release 生命周期。MGPU_WGC_QUEUE=0 回退 next_latest。
    bool next_queued(FrameArrival& out);

    // 抓取的**物理**像素尺寸（WGC item.Size()，已含 DPI 缩放）。
    // 注意 GetClientRect 给的是逻辑尺寸（本机 3072x1728 vs 物理 3840x2160 = 125%）。
    uint32_t width() const;
    uint32_t height() const;

    // ★ 2026-12-19 P1：等待 WGC FrameArrived 事件（CreateFreeThreaded 内部线程 → SetEvent）。
    //   超时/无事件返回 false；用来替代 Sleep(1) 轮询重试。
    bool wait_arrival(uint32_t timeout_ms);

    // ★ 2026-12-19（1X/菜单）：生产端停发时 marker 会冻结/缺失，lane/队列的
    //   “同 fid = 重复帧”去重会把实时的菜单/加载画面全部丢掉（worker 空转 Skip、
    //   主线程 pf_q.take() 卡 ~1s）。onex=true 时：不做 marker 去重（跳过 marker
    //   解码），每个 WGC 交付帧都当作新颜色交给颜色直通。
    void set_onex(bool on);

    // ★ 2026-12-19（颜色动态尺寸）：被捕获窗口尺寸变化（4K<->2K）时重建 frame pool/session。
    //   返回 true = 已重建（调用方下一拍再取帧）；无变化返回 false。
    bool refresh_size();

    // ★ 2026-12-19 验证实验：对一帧 WGC 纹理采样 gw*gh 个块（每块 8x8 中心像素），
    //   返回块平均亮度（FP16/R10 通用）；避开 marker 四角（网格中心采样）。
    bool verify_sample(ID3D11Texture2D* tex, float* out_luma, uint32_t gw, uint32_t gh);

private:
    // 环纹理拷贝 + marker 读 + 填 out（next/next_latest 共用）
    bool emit(ID3D11Texture2D* src, FrameArrival& out);
    // ★ 2026-12-19 P4：从独立 capture lane 的 rawq FIFO 最旧优先取一帧。
    bool next_from_lane(FrameArrival& out);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace mgpu::fg
#endif  // _WIN32
