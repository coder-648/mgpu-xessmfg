// ============================================================================
//  mgpu_xessmfg / runtime / colour_source.h
//
//  ★ 2026-12-18：消费者侧**颜色来源抽象**（双版本隔离，互不耦合）：
//    · ColourProto::Wgc    -> WgcColourSource    （host_colour_wgc_win.cpp）
//        WgcCapture(DWM 抓窗) -> ColourBridge.update(D3D11 共享纹理) -> 配对协议
//    · ColourProto::Stream -> StreamColourSource （host_colour_stream_win.cpp）
//        环 publication 同槽同 fence（颜色=MV=DP=UI）-> ColourBridge D3D12 源纹理
//        无 WGC / 无 D3D11 / 无 marker；packet_paired()=true，流水线走独立 packet 路径
//
//  两个实现只通过本接口被 HostCtx / host_init / host_pipeline 调用；
//  新增第三种颜色来源只需实现 IColourSource + 工厂分支，不改流水线。
// ============================================================================
#pragma once
#include <cstdint>
#include <memory>
#ifdef _WIN32
#include <d3d12.h>

namespace mgpu::host {

struct HostCtx;

enum class ColourProto : uint32_t {
    Wgc    = 0,   // 窗口抓取（旧主路径）
    Stream = 1,   // 环内颜色流（与 MV/DP 同槽同 fence）
};

class IColourSource {
public:
    virtual ~IColourSource() = default;
    virtual const char* name() const = 0;     // "wgc" | "stream"

    // true = 颜色来自环 publication 槽（packet 模式）：流水线走 stage_capture_packet，
    //        不走 WGC 重复守卫 / marker 配对 / pub_stall。
    virtual bool packet_paired() const = 0;

    // 首次初始化（WGC: WgcCapture + ColourBridge.init；stream: 无额外资源）。
    // 失败返回 false（调用方中止初始化）。
    virtual bool init(HostCtx& h) = 0;
    // 首帧预热（WGC: 同步等首帧颜色并做一次 colour.update；stream: 空操作）。
    virtual void warmup(HostCtx& h) { (void)h; }
    // 游戏窗口重采纳（WGC 重新绑定 capture；stream 空操作）。
    virtual void on_window_reacquire(HostCtx& h) = 0;
    // ★ 2026-12-23（切档/重排）：生产端 re-layout（anchor 代次变化）→ 消费端 ring 重开后
    //   调用。stream 源必须清掉指向旧映射/旧槽的缓存（slot_/have_/colour_only_ 等）；
    //   WGC 源与环无关，空操作。
    virtual void on_layout_reset(HostCtx& h) { (void)h; }
    virtual void shutdown(HostCtx& h) = 0;

    // 取一帧新颜色（WGC: drain_game；stream: 取一个环 publication）。
    //   成功时更新 h.cap_fid / h.cap_qpc_ms / h.cap_frames / 延迟统计并 return true。
    virtual bool acquire(HostCtx& h) = 0;

    // 在 prep command list 上准备颜色（WGC: 空操作；stream: 槽 buffer -> bridge 纹理）。
    virtual void prepare(HostCtx& h, ID3D12GraphicsCommandList* cl) = 0;

    // ---- ★ 2026-12-25（消费卡·颜色预取）----
    // 提前把**下一帧** publication 的颜色解码到下一张 sink（录进 cl；调用方负责 Close/提交/等 fence）。
    //   返回 true = 已录制并 commit sink；false = 没有可预取的帧（调用方 Close 但不提交）。
    virtual bool prefetch_next(HostCtx& h, ID3D12GraphicsCommandList* cl) { (void)h; (void)cl; return false; }
    // 是否有「已解好待用」的预取帧
    virtual bool prefetch_pending() const { return false; }
    // 当前 acquire 到的帧（slot_/seq_）是否正是预取那一帧 → prepare 无需解码
    virtual bool prefetch_hit() const { return false; }
    // 命中时把预取那张 sink 正式提交为「当前 sink」（h.colour.sink）；**不在 prefetch_next 里提交**——
    // 否则当前批的 PrepSlot.sink 会被换成下一帧的 sink（真机 抖动/错乱 的根因）。
    virtual void prefetch_commit(HostCtx& h) { (void)h; }
    // 清掉预取标记（命中消费 或 不匹配丢弃）
    virtual void prefetch_consume() {}

    // ---- packet 模式信息（仅 packet_paired()==true 有意义）----
    virtual uint32_t packet_slot() const { return 0u; }
    virtual uint64_t packet_seq() const { return 0ull; }
    // 相邻输入间隔（µs 帧元数据差分）；无则 false。
    virtual bool packet_in_dt(double* dt_ms) const { (void)dt_ms; return false; }
    // true = 本 publication 只有颜色（kFrameColourOnly：菜单/FG off），无 MV/DP/UI。
    virtual bool packet_colour_only() const { return false; }
    // ★ 2026-12-27（FG 数据有效性）：当前 publication 的 XmFrameShared.flags
    //   （kFrameColourOnly / kFrameDataInvalid / kFrameCameraFallback / reason 位）。
    virtual uint32_t packet_flags() const { return 0u; }
};

// 工厂：按消费者 TransportPlan 选定的颜色协议构造实现（拥有所有权）。
std::unique_ptr<IColourSource> make_colour_source(ColourProto proto);

}  // namespace mgpu::host
#endif  // _WIN32
