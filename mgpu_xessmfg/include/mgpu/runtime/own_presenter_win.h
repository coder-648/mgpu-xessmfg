// ============================================================================
//  mgpu_xessmfg / include / mgpu / runtime / own_presenter_win.h
//
//  **S2 自持呈现**（39 §17.4 路线 3）的宿主侧入口。
//
//  背景（2026-12-11 审计）：公开 SDK 的 `xefg_swapchain*` 替应用接管按序呈现，
//  proxy `Present` 恒阻塞≈1 批 ⇒ 循环周期被库量化成 4~4.5 vblank，`rpp` 只能到 1.1x。
//  自持呈现把 XeFG 降级为纯插值（内部 `Execute`），链/输出/逐帧上屏全归我们。
//
//  实测依据（本轮）：
//    · 本机 libxess_fg.dll = profile fg78，四个入口 witness 逐字节匹配；
//    · 探针 `mgpu_xefg_exec_probe.exe`：CreateContext/Init/Execute 全通，
//      4K 下 Execute 记录成本 mean=0.81ms / max=2.30ms；
//    · **我们自己的链**上 `Present(sync=1)` 只需 **1.1~1.2ms**（不再等批）⇒ presenter 有时间按格上屏。
//
//  本文件的 `own_presenter_selftest()` 是"接线前的最后一道门"：
//  在**消费者自己的 device/队列/尺寸**上把 CreateContext→(解锁)→Init(k)→一帧 Execute 跑一遍，
//  不改任何渲染路径，只回答"这条链在这台机器上通不通"。
// ============================================================================
#pragma once
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>   // IDXGISwapChain（Present 直接用）
#include <cstdint>

namespace mgpu::host {

struct OwnPresenterSelftest {
    bool     resolved   = false;   // profile 解析（PE + witness）
    bool     unlocked   = false;   // >2x 解锁补丁是否成功
    int      createResult = 0;     // CreateContext
    int      initResult   = 0;     // Init（解锁后的 maxInterp）
    int      execResult   = 0;     // 一帧 Execute
    unsigned interp       = 0;     // 实际被接受的插帧数
    unsigned maxInterp    = 0;     // ★ GetProperties 报告的 maxSupportedInterpolations（权威上限）
    double   execMs       = 0.0;   // 那次 Execute 的记录耗时
    char     detail[192]{};        // 失败原因（人读）
    bool ok() const { return resolved && createResult == 0 && initResult == 0 && execResult == 0; }
};

// 自检：解析 profile → (k>2 时解锁) → CreateContext → Init → 自建输出纹理 → 一帧 Execute。
// 只读 dev/queue，不建窗口、不改渲染路径。`k` = 每批输出帧数（2..6）。
OwnPresenterSelftest own_presenter_selftest(ID3D12Device* dev, ID3D12CommandQueue* queue,
                                            unsigned width, unsigned height, unsigned k);

// ---- 自持呈现实例（S2 主体）----
// 设计（不引入额外 real 纹理）：链归我们，库不再轮转后缓冲 ⇒
//   prev = backbuf[(s0 + bufs - 1) % bufs]（上一批最后呈现的那张）
//   cur  = backbuf[s0]                     （颜色桥刚写好的那张）
//   k 个呈现槽 = s0 .. s0+k-1（连续），顺序 gen1..gen(k-1), real
//   ⇒ real 从 s0 搬到 s0+k-1（一次 4K 拷贝），gen 帧写 s0..s0+k-2。
struct OwnPresenter;

// 建上下文（Resolve + 解锁 + CreateContext + Init）并申请 k-1 张输出。失败返回 null。
// `chain` = 我们自己的链（present 阶段要逐帧取 GetCurrentBackBufferIndex）。
OwnPresenter* own_presenter_create(ID3D12Device* dev, ID3D12CommandQueue* queue,
                                   IDXGISwapChain* chain,
                                   unsigned width, unsigned height, unsigned k);
void own_presenter_destroy(OwnPresenter* p);

// 本批拆成两步（2026-12-11）：
//   A `own_presenter_copy_real`：sink → scratch 真帧。**必须**在下一批 convert 之前完成
//     （颜色 sink 是单缓冲），所以单独一次提交、只等它（~0.3ms）。
//   B `own_presenter_execute`：内部 Execute（k-1 张插值）。**不等**（GPU 5~8ms 藏在队列里）。
//   `realIdx` = 本批用哪张 scratch（0/1，**由宿主按批传递**；成员变量会被 worker 提前改写）。
//   `prevDepth`/`prevMv` 必须是**上一帧**的（复用当前帧的运动向量 ⇒ 重影）。
bool own_presenter_copy_real(OwnPresenter* p, ID3D12GraphicsCommandList* list,
                             unsigned realIdx, ID3D12Resource* sink);
//   `mvW/mvH`、`dpW/dpH` = 这两路流的**原生尺寸**（生产者传什么尺寸就用什么尺寸；
//   XeFG 的 Resource 自带 width/height，允许与颜色不同尺寸 ⇒ 消费端不做上采样）。
// ★ UI 合成（mode 4）：`copy_hudless` 把消费端重建的 hudless 拷进我们的双缓冲，
//   `execute` 再把它作为 Frame.hudless 喂给 XeFG（uiComposition=1）。
bool own_presenter_copy_hudless(OwnPresenter* p, ID3D12GraphicsCommandList* list,
                                unsigned realIdx, ID3D12Resource* hudSrc);
// ★ 2026-12-28：UI 原图（RGBA8_SRGB）→ 双缓冲 uiTex[]（XeFG uiMode=2 BACKBUFFER_UITEXTURE）
bool own_presenter_copy_ui(OwnPresenter* p, ID3D12GraphicsCommandList* list,
                           unsigned realIdx, ID3D12Resource* uiSrc);
bool own_presenter_copy_ui_cq(OwnPresenter* p, ID3D12GraphicsCommandList* copy_list,
                              unsigned realIdx, ID3D12Resource* uiSrc);
bool own_presenter_async_copy_ui(OwnPresenter* p, ID3D12GraphicsCommandList* list,
                                 unsigned slot, ID3D12Resource* uiSrc);
bool own_presenter_async_copy_ui_cq(OwnPresenter* p, ID3D12GraphicsCommandList* copy_list,
                                    unsigned slot, ID3D12Resource* uiSrc);
int  own_presenter_ui_mode(const OwnPresenter* p);

// ---- L4（2026-12-11，对齐 lock_frame 的 --input-copy-queue）----------------
// 把这两张 scratch 的拷贝搬到 **COPY 队列**时用下面两个入口：**不记录任何 barrier**，
// 资源全程停在 COMMON，靠 fence 排序（copy 队列等 prep/上一批 B；B 段等 copy 完成）。
// 调用前提：先 `own_presenter_set_common_scratch(p, true)`（宿主在 `MGPU_OWN_COPY_Q` 生效时调）。
bool own_presenter_copy_real_cq(OwnPresenter* p, ID3D12GraphicsCommandList* copy_list,
                                unsigned realIdx, ID3D12Resource* sink);
bool own_presenter_copy_hudless_cq(OwnPresenter* p, ID3D12GraphicsCommandList* copy_list,
                                   unsigned realIdx, ID3D12Resource* hudSrc);
// true = 两张 scratch 全程 COMMON（拷贝走 COPY 队列）；false = 旧的显式状态迁移。
void own_presenter_set_common_scratch(OwnPresenter* p, bool on);
// 诊断用：把 4 个 parity 的本地 MV 纹理交给 presenter（批末读回用）
void own_presenter_set_diag_mv(OwnPresenter* p, const void* const* texs, unsigned n);
bool own_presenter_execute(OwnPresenter* p, ID3D12GraphicsCommandList* list,
                           unsigned realIdx, ID3D12Resource* depth, ID3D12Resource* mv,
                           ID3D12Resource* prevDepth, ID3D12Resource* prevMv,
                           unsigned mvW, unsigned mvH, unsigned dpW, unsigned dpH,
                           ID3D12Resource* hudCur, ID3D12Resource* hudPrev,
                           const void* xefgConsts);

// 提交后：顺序 **real, gen1..gen(k-1)** 逐帧"copy 到当前后缓冲 + Present(1,0)"。
//   real 已经在当前后缓冲里（颜色桥写的），所以第 0 帧不拷贝、直接 Present。
bool own_presenter_present(OwnPresenter* p, IDXGISwapChain* chain,
                           ID3D12Resource* const* bb, unsigned bufs, unsigned realIdx,
                           bool allow_tearing);
// ★ 2026-12-13（exp/thread-model-v2）：单帧呈现（呈现线程用；不含批级节奏）
bool own_presenter_present_frame(OwnPresenter* p, IDXGISwapChain* chain,
                                 ID3D12Resource* const* bb, unsigned bufs,
                                 ID3D12Resource* src, bool is_real, bool allow_tearing);

// 诊断（host 打日志用）。
int      own_presenter_last_result(const OwnPresenter* p);
double   own_presenter_last_ms(const OwnPresenter* p);
unsigned own_presenter_k(const OwnPresenter* p);
// ★ 2026-12-27（FG 数据有效性）：Execute 输出退化（diag NOT-4X，k=4）单调计数
uint64_t own_presenter_degenerate_count();
// ★ 2026-12-21 P0 埋点：每批 GPU exec（XeFG Execute 的 GPU 时间，环形 timestamp query）。
//   每次 present 轮询已完成槽位；返回最近一次样本的 ms（无样本返回 -1），*out_seq=对应批序号。
double   own_presenter_exec_ms(const OwnPresenter* p, uint64_t* out_seq);
// ★ 2026-12-27：最近一次 exec 样本对应的 Execute k（0=未知）；host 用来丢弃跨档样本。
unsigned own_presenter_exec_k(const OwnPresenter* p);
// ★ V16：prewarm（不 Present）期解析并读回 exec query（让预热结束判据可读 exec）
void     own_presenter_prewarm_tick(OwnPresenter* p);
// ★ 2026-12-15：动态改 k（2..cap+1，cap 默认至少到 4）。OwnPresenter 预先按容量分配
//   outputs（k-1 张），改 k 只改下次 Execute/present 的插值张数，不重建 context/资源。
//   返回 false 表示 k 超出容量被 clamp；实际生效值用 own_presenter_k() 查。
bool     own_presenter_set_k(OwnPresenter* p, unsigned k);
// ★ 2026-12-15：自持呈现是否会消费 HUDless 资源。
//   uiMode==AUTO(0) / BACKBUFFER_HUDLESS(4) 才会在 Execute 里传 hudless + 开 uiComposition；
//   其他模式（NONE=1 等）OwnPresenter 完全不看 hudless ⇒ 宿主 prep 侧不必重建（真机省 2~5.5ms/批）。
bool     own_presenter_wants_hudless(const OwnPresenter* p);
// ★★ 2026-12-14：1X（菜单/无 MV/库关 FG）时只呈现真实帧一次（k 临时=1）。
//   进入 1X 设 true，回 FG 设 false；可在每批 present 前调用（幂等）。
void own_presenter_set_real_only(OwnPresenter* p, bool on);
// 延迟指标（2026-12-22）：本批颜色的 marker frame_id，写进 flip_trace.csv 的 cap_fid 列
void own_presenter_set_cap_fid(OwnPresenter* p, uint32_t cap_fid);
// ★ 插值 rect（OptiScaler XeFG_Dx12.cpp:944-992）：Frame.backbuffer 的有效区（base + size）。
//   w/h == 0 或大于画布 ⇒ 全屏 (0,0,W,H)。outputWidth/Height 始终是画布 W/H。
void own_presenter_set_interp_rect(OwnPresenter* p, uint32_t base_x, uint32_t base_y,
                                   uint32_t w, uint32_t h);
// ★ 2026-12-16（帧序列 gap → 自配对）：当前帧与上一 Execute 帧不连续（接收侧丢帧/skip）时，
//   单帧 MV 不能用于跳帧插值（会幽灵/残影）；置位后下一次 Execute 整帧自配对（previous=current）。
void own_presenter_set_force_self_pair(OwnPresenter* p, bool on);
// ★ 2026-12-26（85 §16.2）：接下来 n 批强制整帧 self-pair（停发/加载恢复后的 settle）
void own_presenter_set_force_self_pair_batches(OwnPresenter* p, int n);
// ★ 2026-12-26（85 §17）：history reset —— 接下来 2 批整帧 self-pair（previous=current）。
//   注：libxess_fg 1.3.1.78 的 SceneDecision detour 只对 SDK swapchain 路径有效，内部 Execute
//   路径不调用它（cut_count 恒 0），所以 reset 语义由 self-pair 批实现（见 .cpp 说明）。
void own_presenter_request_reset_history(OwnPresenter* p);
// ★ 2026-12-20：ring 重排版（DLSS 档位/分辨率切换）后作废 previous MV/DP 缓存：
//   旧的 prevMvRes/prevDepthRes 指向已释放的 ring local 纹理（悬空/尺寸不符），
//   不清会让 XeFG 的 previous 读到脏资源 ⇒ 大片伪影且历史被污染。
//   同时置 forceSelfPair（下一批整帧 self-pair，重置历史）。
void own_presenter_invalidate_prev(OwnPresenter* p);
// ★ 2026-12-20（尺寸变化 → XeFG 模型重置）：销毁/重建 presenter 前先等其所有 GPU 提交完成
//   （present 槽环 p->fence/slotFv），避免释放 in-flight 资源。
void own_presenter_wait_idle(OwnPresenter* p);
// 2026-12-20（切档彻底重置）：还原 xefg-mfg ported model/shader 补丁（下次 create 时重新安装），
//   用于让 XeFG 的“程序/模型表”状态回到干净起点。
void own_presenter_xefg_restore_port();
// ★ 2026-12-25（85 §4）：XeFG context 销毁失败（两次）→ lifetime 不确定；宿主据此改走重启兜底。
bool own_presenter_xefg_lifetime_uncertain();
// ★ 2026-12-20（切档彻底重置 · 库级冷重载）：把 libxess_fg.dll 复制成新文件名并 LoadLibrary
//   一份**新实例**（旧的保留不卸载 —— DllMain detach 已知会 0xC0000005）。
//   之后 create 走新模块：重新 unlock 补丁 + 重新 Install port + 全新 XeFG 进程级静态状态，
//   等价于“重启 consumer”但不动进程/窗口。返回 true=已切换到新实例。
bool own_presenter_cold_reload_fg();

// ============================================================================
//  ★★ 2026-12-22（方案 A，docs/rewrite/71 §3）：**消费端异步 prep/exec 批环**
//  `MGPU_OWN_ASYNC=1` 时 own_presenter_create 建 N 个批槽（默认 4，MGPU_OWN_ASYNC_SLOTS 3..6）：
//   worker：acquire 槽 → A 拷贝（copy_real/hudless_cq）→ B Execute（async_execute）→ submit；
//   presenter：present_slot 按 120Hz 逐帧 copy+Present（内部等 execFv、批末 Signal 释放槽）。
//  默认关闭 ⇒ 返回 false / -1，宿主走原路径（可回退）。
// ============================================================================
bool     own_presenter_async_on(const OwnPresenter* p);
unsigned own_presenter_async_slots(const OwnPresenter* p);
// 取空闲槽（releaseFv 完成才可用）。返回槽号；超时/未启用返回 -1。
int      own_presenter_async_acquire(OwnPresenter* p);
// A 段：sink/hud → 槽位 realTex/hudTex（cq = COPY 队列版 / 非 cq = direct 带 barrier）。
bool     own_presenter_async_copy_real_cq(OwnPresenter* p, ID3D12GraphicsCommandList* copy_list,
                                          unsigned slot, ID3D12Resource* sink);
bool     own_presenter_async_copy_hudless_cq(OwnPresenter* p, ID3D12GraphicsCommandList* copy_list,
                                             unsigned slot, ID3D12Resource* hudSrc);
bool     own_presenter_async_copy_real(OwnPresenter* p, ID3D12GraphicsCommandList* list,
                                       unsigned slot, ID3D12Resource* sink);
bool     own_presenter_async_copy_hudless(OwnPresenter* p, ID3D12GraphicsCommandList* list,
                                          unsigned slot, ID3D12Resource* hudSrc);
// B 段：重置本槽 DIRECT allocator/list 并返回指针（worker 在其上记录 Execute）。
bool     own_presenter_async_reset_slot_lists(OwnPresenter* p, unsigned slot,
                                              ID3D12CommandAllocator** out_alloc,
                                              ID3D12GraphicsCommandList** out_list);
// B 段 Execute（与 own_presenter_execute 同形；资源切到槽位；结果/k/executed 记在槽上）。
bool     own_presenter_async_execute(OwnPresenter* p, ID3D12GraphicsCommandList* list,
                                     unsigned slot, ID3D12Resource* depth, ID3D12Resource* mv,
                                     ID3D12Resource* prevDepth, ID3D12Resource* prevMv,
                                     unsigned mvW, unsigned mvH, unsigned dpW, unsigned dpH,
                                     ID3D12Resource* hudCur, ID3D12Resource* hudPrev,
                                     const void* xefgConsts);
void     own_presenter_async_set_copy_fv(OwnPresenter* p, unsigned slot, uint64_t fv);
// 独立 Execute 队列（方案 B 续；nullptr=未启用，调用方退回 h.queue 做预等待）
ID3D12CommandQueue* own_presenter_async_exec_queue(const OwnPresenter* p);
// ★ 2026-12-22（流式 Execute，MGPU_OWN_STREAM_EXEC=1）：Execute 后该槽是否已按输出拆好命令列表；
//   提交时逐条提交并各自 Signal execFence（slot.outFv[i]），presenter 逐帧等待。
bool     own_presenter_async_stream_ready(const OwnPresenter* p, unsigned slot);
uint64_t own_presenter_async_submit_stream(OwnPresenter* p, unsigned slot, ID3D12CommandList* list0);
// ★ 2026-12-22（消费端 XeLL，MGPU_OWN_XELL_PACE=1）：分时 markers 的 worker 侧接口。
bool     own_presenter_xell_pace_on(const OwnPresenter* p);
uint32_t own_presenter_xell_begin_batch(OwnPresenter* p);   // ++frame_id + SIMULATION_START
void     own_presenter_xell_marker(OwnPresenter* p, uint32_t id, uint32_t marker); // 1=SIM_END 2/3=RENDERSUBMIT_*
void     own_presenter_async_set_xell_id(OwnPresenter* p, unsigned slot, uint32_t id);
void     own_presenter_async_set_fid(OwnPresenter* p, unsigned slot, uint32_t cap_fid);
// 1X/无 MV：本批不跑 Execute（present_slot 自动降为 k=1 real-only）。
void     own_presenter_async_mark_1x(OwnPresenter* p, unsigned slot);
// 放弃已 acquire 但未提交的槽（A 拷贝失败等）：归还且不呈现。
void     own_presenter_async_cancel(OwnPresenter* p, unsigned slot);
void     own_presenter_async_discard(OwnPresenter* p, unsigned slot);
uint64_t  own_presenter_async_ready_us(const OwnPresenter* p, unsigned slot);
// 提交本批（list 可空）+ ++fv + Signal(p->fence)；写槽 execFv/readyUs。返回 fence 值。
uint64_t own_presenter_async_submit(OwnPresenter* p, unsigned slot, ID3D12CommandList* list);
// presenter：呈现一个异步槽批（内部 queue->Wait(execFv)；批末 Signal 释放槽）。
bool     own_presenter_present_slot(OwnPresenter* p, IDXGISwapChain* chain,
                                    ID3D12Resource* const* bb, unsigned bufs, unsigned slot,
                                    bool allow_tearing, bool force_real_only);

}  // namespace mgpu::host
#endif  // _WIN32
