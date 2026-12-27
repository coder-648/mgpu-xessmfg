#pragma once
// ============================================================================
//  k_ceiling.h — 双卡链路动态自适应帧上限（k）纯核（docs/rewrite/66）
//
//  · 两个独立估计器：供给尾部 F_tail（capFrameMs 的 P90 间隔 → 1/P90）；
//    消费卡容量 exec(k)+ovh 的 P90 表（只记满速样本，V2b 教训）；不用 in≈C'/k 自指。
//  · 可行域：K_game={k: k·F_tail ≥ target} ∩ K_cons={cost_p90 ≤ (1−γ)·k/target}；选最小可行 k。
//    降档额外要求 ε_down 余量与容量样本充足；升档由欠供/饥饿快速触发。
//  · 状态机（批计数）：INIT → STEADY → TRANSITION(skip q+settle 批) → VERIFY(M_v 批)；
//    降档失败 → UNDO 回旧 k 并冻结该目标直到证据变化（F_tail 提升 / 场景/布局事件）。
//  · 过渡期不喂估计器、不决策；生命周期冻结（菜单/1X/启动/布局）重置采样。
//  · 纯头文件、无平台依赖、可 Linux 单测。
// ============================================================================
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace mgpu::fg {

class CeilingSelector {
public:
    struct Config {
        double c_hz            = 120.0;
        double target_fps      = 116.0;   // ★ V23：VRR 区间下界 C'（<=0 按 c_hz*(1−c_hz/3600)，120→116）
        // ★ V23（VRR 区间）：上限 C（=c_hz=120）、可接受 FG 输出 [band_lo, band_hi] = [C', C]。
        //   0 ⇒ 由 target_fps / c_hz 推导；显式设成别的值（如 116..120）可以整体平移判定带。
        double band_lo_fps     = 0.0;
        double band_hi_fps     = 0.0;
        int    kmin            = 2;
        int    kmax            = 6;
        int    start_k         = 4;
        double eps_sup         = 0.0;     // K_game 余量（F_tail 本身是尾部，默认 0）
        double eps_down        = 0.03;    // ★ V21n：回到 3%（用户要求降档更激进，允许 verify 兜底/1s 顿挫换低 k）
        double gamma_cons      = 0.03;
        double gpu_bound_frac  = 0.50;    // ★ V21f：busy_p90 ≥ frac·wall 才把 busy 当供给（DLAA 0.86 / 超性能 0.77 / 加载 0.2 排除）    // 容量余量（V15：5%→3%，只做"明显不可行"兜底；丢帧交给 slip 证据 + FG 优化）
        double supply_window_ms = 1500.0;
        int    supply_min_samples = 8;
        int    cons_window     = 64;
        int    cons_min_samples = 8;
        // ★ 2026-12-27（PBZ 真机 k 偏高一档）：容量表样本最大年龄（ms；0=不过期=旧行为）。
        //   旧行为只按条数（cons_window）滚动：某档瞬时高负载写入几笔高 exec 后，若该档
        //   不再运行（没有新样本覆盖），ConsProven 永远 false → k 卡高一档。
        //   带时间窗后，旧样本过期 → ConsProven 回退到按当前档线性估算，exec 变低后能降档。
        double cons_max_age_ms = 15000.0;
        double full_rate_frac  = 0.95;
        double dwell_down_ms   = 600.0;    // ★ V21m（真机实验）：1200→600ms，降档更及时
        int    up_trigger_batches = 2;    // ★ V21m：4→2（升档更激进）
        int    under_fast_batches = 2;   // 短窗/starved 快速欠供触发
        double under_frac      = 0.01;    // ★ V23（VRR 区间）：欠供判据 = out < band_lo*(1−under_frac)
                                          //   （1% 噪声死区；之前 5% 会把 110~116 也当"贴顶"→ 掉出区间不升档）
        // ★ 2026-12-28（PRAGMATA 4→5 假升档）：slip 证据门（outBelowBand）的带边容差。
        //   0 = 旧行为（bandEdge = bandLo，即 116）；env MGPU_K_CEIL_UNDER_FRAC 同时设 under_frac 与本值。
        double band_edge_frac  = 0.0;
        // ★ 2026-12-28（换档爬升瞬态）：名义输出 `underOut` 必须**连续**低于带边这么长时间才算欠供。
        //   降 k 后游戏从旧限帧爬到新限帧需要 ~0.5s（例 4→3：30fps→40fps，`outSel` 110→120），
        //   而 gpu_busy 在爬升中基本不变（17.6~20.6ms 与 hz 无关）⇒ 降档瞬态不该触发升档。
        //   0 = 旧行为（立即）；PRAGMATA 设 1500ms：只有“真爬不上来”（k=3 CPU-bound 卡在 105）才会升。
        double under_slow_ms   = 0.0;
        // ★ 2026-12-28：gpu_busy 来源 = DXGK（内核每进程 RunningTime）时为 true。
        //   DXGK 是权威统计（不受限帧 wall/提交条数影响）→ Feed 里跳过 gpu_bound_frac 的 busy/wall 门
        //   （该门只为过滤旧探针在菜单/加载时的“小 busy”样本；DXGK 由采样窗口/新鲜度过滤）。
        bool   gpu_busy_authoritative = false;
        // ★ 2026-12-28（PRAGMATA）：verify/升档改用「消费卡能不能按节拍吐出 k 帧」口径：
        //   verify 只看 我们自己的 exec 是否在 tick 预算内 + 无 starve；升档只看 starve/供给(underCap)/exec 超预算。
        //   不再依赖 DXGI FrameStatistics 的 out/slip（消费卡无硬件 flip meter，flip 计数不可靠：
        //   实测 2077/Wuchang 正常轮也仅 114.6~115.3 “flips/s”，而 out_meas 为 116~120）。
        bool   verify_by_exec = false;
        // ★ 2026-12-28：**跳过 verify 环节**（Transition 后直接回 Steady）。
        //   依据：升/降 k 已由 gpu_busy（供给）与 under（欠供）驱动；试降错了时
        //   名义输出/欠供会立刻把 k 拉回并记一次 down 失败（shortDownFail→退避），不需要专门 verify 阶段。
        bool   verify_skip = false;
        // ★ 2026-12-28：**k 只由 gpu_busy 决定**（唯一依赖）：
        //   需要的最小 k = ceil(target / F_tail)（F_tail = 游戏 gpu_busy 换算的可持续输入率）。
        //   不看 out/slip/starve/verify，只看“游戏渲染能力允许多小的 k”。
        bool   gpu_busy_only = false;
        double top_frac        = 1.00;    // ★ V23（VRR 区间）：贴顶判据 = out ≥ band_lo*top_frac
                                          //   （= VRR 区间下界 116；116~120 都算带内；之前 0.95 → 110.2 太松）
        // ★ V24（VRR 带容忍 —— 用户口径：动态档位的目的是高帧低 k，渲染卡满载+轻微欠供只要
        //   FG 后输出仍在 VRR 区间 [band_lo, C]（120Hz→116~120）就不升档）：
        //   · 短窗（~0.18s）欠供判据用更松的 under_short_frac：0.18s 窗内丢 1 帧（≈115.4）不算欠供，
        //     丢 ~2 帧（≈110.6）才走快速升档；长窗 under_frac（<114.84）不变。
        //   · 真机（2026-12-24 auto 档 4K 原生）：k=3 时 GPU busy p90 24.6+prod 1.1≈25.7ms > tick 25ms
        //     → 长窗 out 117.8~120（带内）但短窗偶发 <114.84 → 旧逻辑 6 次 under 升回 k=4，3↔4 振荡。
        double under_short_frac = 0.05;
        // ★ V24：proactive slip 升档（mode 1 丢帧证据）只在 out 已跌出带下界（out < band_lo）才算；
        //   带内 slip 属"轻微欠供"，容忍不升档（0 = 旧行为：out 贴顶就按 slip 升）。
        bool   slip_needs_out_below_band = true;
        // ★ V25（带内不升档补全 —— 真机 2026-12-24 单 epoch 数据）：
        //   k=3 稳在 120 时偶发一帧 L≈26–30ms → 该批 3 个 present 迟到 → 0.18s 短窗瞬时 ~103，
        //   underShort(2 批) / slipfast(单批 slip≥3) 就把 k 拉回 4（事件处 out 仍 116.3~116.9 带内）。
        //   新规则：短窗/slip 证据必须叠加 (长窗已出带 underOut) 或 (短窗深跌 < bandLo*(1−deep_frac))。
        bool   band_gate_short = true;         // 0 = 旧行为（只看短窗/slip 就升档）
        double under_short_deep_frac = 0.15;   // 短窗"深跌"阈值（120Hz→98.6）
        // ★ V25（退避）：down 后 ≤ down_short_ms 内就被 under/slip/slipfast 拉回 → 也算一次降档失败
        //   （记 retryK_ + 退避）；退避到期只解禁重试，不清 failCount_（旧代码一起清零 → 恒 15s 重试）。
        double down_short_ms = 5000.0;
        int    transition_skip_batches = 6;
        int    settle_batches  = 4;      // ★ V21m：8→4（升档更激进）
        int    verify_batches  = 16;
        double verify_tol      = 0.03;    // V16b：校验容差 6%→3%（避免 94% 输出被当成降档成功）
        // ★ V22：校验改用缺帧预算（slip/expected）：≤ verify_miss_frac 视为可接受（DWM 保持上一帧=隐式重复帧）
        // ★ V24：0.015→0.03 —— 与 VRR 带下界对齐（120→116 = 3.3% 丢帧仍在带内 ⇒ 算成功）；
        //   真机 k=3 满负荷时 verify 期 1 次 slip 就 UNDO（2 次 undo/epoch）→ 与"带内即可接受"口径冲突。
        double verify_miss_frac = 0.03;
        double init_ms         = 400.0;
        int    init_min_batches = 16;
        double unblock_gain    = 0.10;    // ★ V21i：15%→10%（平滑后 F 噪声小；大场景波动 45↔39Hz ~15% 需要能解锁）
        // ★ V19（真机）：降档失败后重试冷却（毫秒）。真机 work/period 供给信号不可靠（UE5 异步呈现
        //   队列使 work 在限帧器压住时偏小且 10~22ms 抖动），按 Ftail 提升解锁会立刻重试→振荡；
        //   改为时间冷却（默认 120s；0=仅 layout/scene 事件才解锁）。
        double block_retry_ms  = 60000.0;
        // ★ V21m（用户要求）：默认**关闭 DOWN_BLOCKED**——降档失败后不封锁，条件满足即可及时再降
        //   （真机实验：观察是否出现抖动；可用 MGPU_K_CEIL_DOWN_BLOCK=1 恢复封锁）
        bool   down_block      = false;
        // ★ V21n：no-block 模式下的「失败退避」：同一档失败后退避 base×2^(n−1)（上限 300s）；
        //   F_tail 提升 ≥5% 或 FREEZE/layout 立即清零（既不过度封锁，也不无限重试）
        double down_retry_base_ms = 15000.0;   // ★ V21l：300s→60s（真机：菜单/场景切换后旧 blocked 证据已失效，不应长期卡高 k）
        // ★ V10（2026-12-21）：启动暖机。4K 满速 exec 有 ~5s 高平台（V9_4k_full_stream：
        //   k4 32.8 / k5 44.1 / k6 50.8 起步，暖机后 39.5）→
        //   ① 暖机期 exec 样本不进容量表（否则把可行档误标为不可行）；
        //   ② 暖机期若欠供直接跳到 kmax（避免逐档爬每档都欠供丢 vblank）。
        double warmup_ms       = 5000.0; // 0=关闭
        // ★ V12（2026-12-21）：容量余量主动升档。暖机后若当前档 ConsP90+ovh > (1−γ)·k/C
        //   （余量不足，如 4K k4 仅 ~10% 余量 → 单批过预算偶发丢 vblank）→ 连续 up_trigger_batches
        //   批后主动升到有容量余量的更高档（不依赖 out 先掉）。
        // ★ V13（2026-12-21）：主动升档策略。
        //   0=off / 1=evidence(默认: 实测丢帧证据 slip + γ 余量兜底) / 2=margin(仅余量)
        //   "丢帧问题交给 FG 性能优化"：余量阈值只做明显过载兜底，真正触发看 slip（ΔRefresh>k）
        int    proactive_mode  = 1;
        int    warmup_jump_batches = 2;  // 连续欠供批数 → 跳 kmax
        double warmup_under_frac = 0.05; // 欠供判据：out < target*(1−0.05)
        // ★ V13：丢帧证据（slip）窗口/阈值：窗口内累计 slip ≥ slip_trigger → 主动升档
        double slip_window_ms  = 3000.0;
        int    slip_trigger    = 2;
        // ★ V21m：slipfast 触发阈值（1=单批 slip≥1 立即升档，最激进）
        int    slip_fast_trigger = 2;      // 窗口内累计 slip 至少这么多才考虑升档
        // ★ 2026-12-27（RE Engine PRAGMATA）：slipfast 钝化 —— (shortTrig||starved) 必须连续
        //   slip_fast_hold 个窗口才升档（1=旧行为）。真机：单个迟到批（take 26.6ms）把 out 拉到
        //   113.4 就永久把 k +1（且降不回来）。
        int    slip_fast_hold  = 1;
        // ★★ 2026-12-27 late：DXGK 的“每进程 GPU 忙时”在进程竞争下**多计**（PRAGMATA 实测
        //   游戏 16.76ms/帧 + 我们 29.4ms/批 = 1.11 s/s，而整卡 node0 只有 0.78 s/s）⇒
        //   不能拿它当降档的预算门（会把本来能跑的 k=4 否决：16.8+23.5=40.3 > 34.5）。
        //   默认 **off**：降档只走闭环（我们自己的 exec 容量表 + verify/UNDO/退避）。
        bool   gpu_own_budget  = false;
        //   供给安全系数（DXGK 的 RunningTime 是真实占用，留一点余量防场景抖动）
        double gpu_own_safety  = 1.05;
        double slip_lost_frac  = 0.03;   // 且丢失比例 ≥ 期望刷新数的 3%（区分偶发 1 slip 与持续过载）
    };
    enum class State { Init, Steady, Transition, Verify, Undo, Freeze };
    enum class Reason { None, Up, Down, Undo, Accept, Blocked, Lifecycle };

    struct Input {
        double nowMs      = 0.0;
        int    kApplied   = 0;     // 本批实际执行的 k（0=按目标）
        double capFrameMs = 0.0;   // 供给能力样本（真帧周期 ms；0=无）
        double outFps     = 0.0;   // 滑窗实测输出 fps（0=未知；长窗 ~0.6s）
        double outFpsShort = 0.0;  // 短窗输出 fps（~0.2s；快速发现短暂欠供；0=无）
        // ★ V13：本批 ΔRefreshCount − k_applied（**带符号**；>0 丢帧，<0 为批边界采样噪声，窗口内求和抵消）
        int    slipVblanks = 0;
        double execMs     = 0.0;   // 本批消费卡 XeFG exec（0=未知）
        double ovhMs      = 0.0;   // 本批固定开销（prep+submit）
        // ★ V21e：GPU 帧忙时探针（DfSync.gpu；fakerFG 探针，~1Hz 发布）
        double gpuBusyP90Ms = 0.0; // 游戏自身队列 GPU 渲染耗时 p90（逐提交 before/after 求和）
        double gpuWallMs    = 0.0; // 同窗 Present 间隔 p50（判 GPU-bound）
        // ★★ 2026-12-27（PRAGMATA/RE）：**每进程真实 GPU 忙时**（DXGK RunningTime，引擎无关）
        //   gameGpuMs = 游戏进程每帧真实 GPU 忙时（p90，ms）；ownGpuMs = 消费者进程每批（XeFG/copy/flip）。
        //   供给：gameGpuMs 换算最高输入率；预算：gameGpuMs + ownGpuMs(k) ≤ (1−γ)·k/120。
        double gameGpuMs    = 0.0;
        double ownGpuMs     = 0.0;
        // ★ 2026-12-28：本次 gpuBusy 来自 DXGK（内核每进程统计）→ Feed 跳过 busy/wall 门
        bool   gpuBusyAuthoritative = false;
        // ★ 2026-12-24（渲染卡成本模型）：producer 每帧成本 = CPU busy + encode sum。
        //   真实渲染卡每帧成本 T_render = gpuBusyP90Ms + prodCostMs（producer 在独立队列/DMA 上的
        //   colour/MV/DP 编码 + CPU 提交，gpu-busy 探针看不到）。
        double prodCostMs     = 0.0;
        bool   prodCostValid  = false;
        // ★ V21e：短释放窗口的新供给证据刚到（本批）→ 允许解除 DOWN_BLOCKED 重试降档
        bool   supplyFresh = false;
        // ★ V15：out 观测窗口是否已"settled"（k 变更后窗口重建期，含上一档遗留翻转 ⇒ 不能用于校验）
        bool   outSettled = true;
        bool   starved    = false;
        bool   layoutReset = false;
        bool   sceneEvent  = false;
        bool   frozen      = false;
    };

    explicit CeilingSelector(Config cfg);
    CeilingSelector();
    void Configure(const Config& cfg);
    void Reset();
    int  Update(const Input& in);

    int    TargetK() const { return curK_; }
    State  state() const { return state_; }
    Reason LastReason() const { return reason_; }
    bool   InTransition() const {
        return state_ == State::Transition || state_ == State::Verify || state_ == State::Undo;
    }
    const char* StateName() const;
    const char* ReasonName() const;
    const char* TriggerName() const { return trig_; }   // ★ V17：触发来源 warmjump/slip/margin/under/down
    double Ftail() const;
    double Fsup() const;
    // ★ V23（VRR 区间）：[BandLoHz, BandHiHz] = 可接受的 FG 输出带（120Hz 面板 → [116,120]）
    double BandLoHz() const { return cfg_.band_lo_fps; }
    double BandHiHz() const { return cfg_.band_hi_fps; }
    int    SupplySamples() const { return supN_; }
    double ConsP90(int k) const;
    int    ConsSamples(int k) const;
    bool   Feasible(int k) const;
    int    BlockedK() const { return blockedK_; }
    // ★ V14：slip 证据状态（日志/真机标定用）
    int    SlipAccum() const { return slipAccum_; }
    int    SlipWinN() const { return slipWinN_; }
    int    ProactiveMode() const { return cfg_.proactive_mode; }
    double GammaCons() const { return cfg_.gamma_cons; }

private:
    static constexpr int kSupCap = 64;
    struct Sup { double ms = 0.0; double t = 0.0; };
    struct Cons { double v[64]{}; double t[64]{}; int head = 0; int count = 0; };

    int  ClampIdx(int k) const { return std::clamp(k - cfg_.kmin, 0, 7); }
    void ClearSupply() { supN_ = 0; }
    void ClearCons() { for (auto& t : cons_) { t.head = 0; t.count = 0; } }
    bool ConsAllowedForUp(int k) const;
    bool ConsProven(int k) const;
    bool InWarmup(double now) const {
        return (cfg_.warmup_ms > 0.0) && (tFirstMs_ >= 0.0) &&
               ((now - tFirstMs_) < cfg_.warmup_ms);
    }
    void Feed(const Input& in, double now);
    void BeginChange(int nk, int kind, double now);
    void NoteDownFail(double now);   // ★ V25：记一次降档失败（retryK_/failCount_/退避）

    Config cfg_{};
    int    curK_ = 4, oldK_ = 4;
    State  state_ = State::Init;
    Reason reason_ = Reason::None;
    const char* trig_ = "-";
    int    changeKind_ = 0;         // +1 up, -1 down, 0 undo/none
    int    sinceEff_ = 0;
    int    verifyN_ = 0, verifyBad_ = 0, verifyGood_ = 0;
    int    verifyMiss_ = 0;
    int    underRun_ = 0;
    int    underFastRun_ = 0;
    int    execOverRun_ = 0;           // verify_by_exec：连续 exec 超预算批数
    double underSlowSinceMs_ = -1.0;   // 名义输出连续出带的起点（under_slow_ms 用）
    double downSinceMs_ = -1.0;
    double tInitMs_ = -1.0;
    int    totalBatches_ = 0;
    int    blockedK_ = 0;
    double blockedFtail_ = 0.0;
    double blockedAtMs_ = -1.0;
    int    failCount_ = 0;
    double retryAtMs_ = -1.0;
    int    retryK_ = 0;            // ★ V21n：no-block 模式下的失败退避记录（与 blockedK_ 分开）
    double retryFtail_ = 0.0;
    double downOkMs_ = -1.0;       // ★ V25：最近一次降档 verify 通过的时刻（短命成功判失败用）
    int    sinceSteady_ = 0;
    int    slipBurstRun_ = 0;
    int    slipLowRun_ = 0;        // ★ 2026-12-27：连续欠供窗口数（slip_fast_hold 用）
    int    bandLowRun_ = 0;       // ★★ 2026-12-27：连续「out 在带下沿之下」的批数（proactive slip 也要持续证据）
    double gpuGameMs_ = 0.0;      // ★★ 2026-12-27：本批的游戏每帧真实 GPU 忙时
    double gpuOwnMs_ = 0.0;       // ★★ 2026-12-27：本批的我们每批真实 GPU 忙时
    Sup    sup_[kSupCap]{};
    int    supN_ = 0;
    Cons   cons_[8]{};
    double nowMs_ = 0.0;            // ★ 2026-12-27：最近一次 Update 的时刻（容量表老化判断用）
    double tFirstMs_ = -1.0;        // 首次 Update 时刻（暖机起点）
    int    warmJumpRun_ = 0;
    int    consTightRun_ = 0;
    int    slipAccum_ = 0;          // 窗口内 Σ(ΔRefresh−k)（带符号，抗批边界 ±1 噪声）
    int    slipWinN_ = 0;
    double slipWinStartMs_ = -1.0;
};

inline void CeilingSelector::Configure(const Config& c) {
    cfg_ = c;
    if (cfg_.c_hz < 20.0) { cfg_.c_hz = 120.0; }
    if (cfg_.target_fps <= 0.0) {
        cfg_.target_fps = cfg_.c_hz - cfg_.c_hz * cfg_.c_hz / 3600.0;
    }
    if (cfg_.target_fps <= 20.0) { cfg_.target_fps = cfg_.c_hz; }
    // ★ V23（VRR 区间）：默认 [C', C]（120 → [116,120]）；显式给 band_lo/hi 则以给出值平移判定带
    if (cfg_.band_lo_fps <= 0.0) { cfg_.band_lo_fps = cfg_.target_fps; }
    if (cfg_.band_hi_fps <= 0.0) { cfg_.band_hi_fps = cfg_.c_hz; }
    if (cfg_.band_hi_fps < cfg_.band_lo_fps) { cfg_.band_hi_fps = cfg_.band_lo_fps; }
    cfg_.kmin = std::max(1, cfg_.kmin);
    cfg_.kmax = std::max(cfg_.kmin, cfg_.kmax);
    cfg_.kmax = std::min(cfg_.kmax, cfg_.kmin + 7);
    cfg_.start_k = std::clamp(cfg_.start_k, cfg_.kmin, cfg_.kmax);
    cfg_.eps_down = std::max(0.0, cfg_.eps_down);
    cfg_.supply_min_samples = std::max(2, cfg_.supply_min_samples);
    cfg_.cons_window = std::clamp(cfg_.cons_window, 2, 64);
    cfg_.verify_batches = std::max(1, cfg_.verify_batches);
    cfg_.up_trigger_batches = std::max(1, cfg_.up_trigger_batches);
    cfg_.warmup_ms = std::max(0.0, cfg_.warmup_ms);
    cfg_.warmup_jump_batches = std::max(1, cfg_.warmup_jump_batches);
    cfg_.warmup_under_frac = std::clamp(cfg_.warmup_under_frac, 0.0, 0.5);
    cfg_.gamma_cons = std::clamp(cfg_.gamma_cons, 0.0, 0.5);
    cfg_.proactive_mode = std::clamp(cfg_.proactive_mode, 0, 2);
    cfg_.slip_window_ms = std::max(100.0, cfg_.slip_window_ms);
    cfg_.slip_trigger = std::max(1, cfg_.slip_trigger);
    cfg_.slip_fast_trigger = std::max(1, cfg_.slip_fast_trigger);
    cfg_.slip_fast_hold = std::max(1, cfg_.slip_fast_hold);
    cfg_.slip_lost_frac = std::clamp(cfg_.slip_lost_frac, 0.0, 0.5);
    cfg_.block_retry_ms = std::max(0.0, cfg_.block_retry_ms);
    cfg_.verify_miss_frac = std::clamp(cfg_.verify_miss_frac, 0.0, 0.2);
    cfg_.under_short_frac = std::clamp(cfg_.under_short_frac, 0.0, 0.5);
    cfg_.under_short_deep_frac = std::clamp(cfg_.under_short_deep_frac, 0.0, 0.6);
    cfg_.down_short_ms = std::max(0.0, cfg_.down_short_ms);
    Reset();
}

inline void CeilingSelector::Reset() {
    curK_ = cfg_.start_k;
    oldK_ = curK_;
    state_ = State::Init;
    reason_ = Reason::None;
    trig_ = "-";
    changeKind_ = 0;
    sinceEff_ = 0;
    verifyN_ = verifyBad_ = verifyGood_ = 0;
    verifyMiss_ = 0;
    sinceSteady_ = 0;
    underRun_ = 0;
    underFastRun_ = 0;
    downSinceMs_ = -1.0;
    tInitMs_ = -1.0;
    totalBatches_ = 0;
    blockedK_ = 0; blockedFtail_ = 0.0;
    supN_ = 0;
    ClearCons();
    tFirstMs_ = -1.0;
    warmJumpRun_ = 0;
    consTightRun_ = 0;
    slipAccum_ = 0;
    slipWinN_ = 0;
    slipWinStartMs_ = -1.0;
    slipLowRun_ = 0;
    bandLowRun_ = 0;
    blockedAtMs_ = -1.0;
    failCount_ = 0;
    retryAtMs_ = -1.0;
    retryK_ = 0;
    retryFtail_ = 0.0;
    downOkMs_ = -1.0;
}

inline const char* CeilingSelector::StateName() const {
    switch (state_) {
    case State::Init: return "init";
    case State::Steady: return "steady";
    case State::Transition: return "transition";
    case State::Verify: return "verify";
    case State::Undo: return "undo";
    default: return "freeze";
    }
}
inline const char* CeilingSelector::ReasonName() const {
    switch (reason_) {
    case Reason::Up: return "up";
    case Reason::Down: return "down";
    case Reason::Undo: return "undo";
    case Reason::Accept: return "accept";
    case Reason::Blocked: return "blocked";
    case Reason::Lifecycle: return "lifecycle";
    default: return "-";
    }
}

inline double CeilingSelector::Ftail() const {
    if (supN_ < 2) { return 0.0; }
    double arr[kSupCap];
    for (int i = 0; i < supN_; ++i) { arr[i] = sup_[i].ms; }
    std::sort(arr, arr + supN_);
    const double p90 = arr[std::min(supN_ - 1, static_cast<int>(std::lround(0.90 * (supN_ - 1))))];
    return (p90 > 0.05) ? (1000.0 / p90) : 0.0;
}
inline double CeilingSelector::Fsup() const {
    if (supN_ < 2) { return 0.0; }
    double arr[kSupCap];
    for (int i = 0; i < supN_; ++i) { arr[i] = sup_[i].ms; }
    std::sort(arr, arr + supN_);
    const double p50 = arr[supN_ / 2];
    return (p50 > 0.05) ? (1000.0 / p50) : 0.0;
}
inline double CeilingSelector::ConsP90(int k) const {
    if (k < cfg_.kmin || k > cfg_.kmax) { return -1.0; }
    const Cons& t = cons_[ClampIdx(k)];
    if (t.count <= 0) { return -1.0; }
    double arr[64];
    int n = 0;
    const int cnt = std::min(t.count, cfg_.cons_window);
    const int start = ((t.head - cnt) % cfg_.cons_window + cfg_.cons_window) % cfg_.cons_window;
    for (int i = 0; i < cnt; ++i) {
        const int idx = (start + i) % cfg_.cons_window;
        if (cfg_.cons_max_age_ms > 0.0 && (nowMs_ - t.t[idx]) > cfg_.cons_max_age_ms) { continue; }
        arr[n++] = t.v[idx];
    }
    if (n <= 0) { return -1.0; }
    std::sort(arr, arr + n);
    return arr[std::min(n - 1, static_cast<int>(std::lround(0.90 * (n - 1))))];
}
inline int CeilingSelector::ConsSamples(int k) const {
    if (k < cfg_.kmin || k > cfg_.kmax) { return 0; }
    const Cons& t = cons_[ClampIdx(k)];
    if (t.count <= 0) { return 0; }
    if (cfg_.cons_max_age_ms <= 0.0) { return t.count; }
    // ★ 2026-12-27：只数未过期的样本（过期样本不再阻塞 ConsProven / margin）
    int n = 0;
    const int cnt = std::min(t.count, cfg_.cons_window);
    for (int i = 0; i < cnt; ++i) {
        if ((nowMs_ - t.t[i]) <= cfg_.cons_max_age_ms) { ++n; }
    }
    return n;
}
inline bool CeilingSelector::ConsAllowedForUp(int k) const {
    if (k < cfg_.kmin || k > cfg_.kmax) { return false; }
    const double p90 = ConsP90(k);
    if (p90 < 0.0) { return true; }                     // 未知：升档乐观允许
    const double budget = static_cast<double>(k) * 1000.0 / cfg_.target_fps;
    return p90 <= (1.0 - cfg_.gamma_cons) * budget;
}
inline bool CeilingSelector::ConsProven(int k) const {
    if (k < cfg_.kmin || k > cfg_.kmax) { return false; }
    const double budget = static_cast<double>(k) * 1000.0 / cfg_.target_fps;
    // ★★ 2026-12-27（PRAGMATA/RE）：真实 GPU 预算——游戏每帧 GPU 忙时 + 我们每批 GPU 忙时
    //   （当前档实测，按 k 线性缩放）必须装进这一档的 tick。旧的容量表只看 exec（含 fence 等待），
    //   无法表达「游戏自身 GPU 时间也要占预算」这条真正约束（k=4 差 1.4ms 就是这么漏掉的）。
    //   ★ 口径：门限用 1.00×budget（不留 γ 余量）—— 贴边的档（PRAGMATA k=4）允许先试，
    //   失败由 verify（out < band 下沿）→ UNDO + 退避兜底；否则 k 永远回不到最优档。
    if (cfg_.gpu_own_budget && gpuGameMs_ > 0.1 && gpuOwnMs_ > 0.0) {
        const double cur = static_cast<double>((curK_ > 0) ? curK_ : 1);
        const double own_k = gpuOwnMs_ * (static_cast<double>(k) / cur);
        if (gpuGameMs_ + own_k > budget) { return false; }
    }
    double p90 = ConsP90(k);
    if (ConsSamples(k) < cfg_.cons_min_samples) {
        // 未访问过的更低档：用当前档实测 p90 作上界。
        // ★ V18（真机实测）：常量上界（exec(k)≤exec(curK)）过于保守——真机 exec 近似 ∝ k
        //   （PBZ: k2 10.4 / k3 14.9 / k4 23.1 / k5 30.6 / k6 33.2 ms），会导致 k4 之后永远下不去。
        //   改为线性上界：exec(k) ≤ exec(curK)·k/curK。
        if (k < curK_ && ConsSamples(curK_) >= cfg_.cons_min_samples) {
            p90 = ConsP90(curK_) * static_cast<double>(k) / static_cast<double>(curK_);
        } else if (ConsSamples(curK_) <= 0 && ConsSamples(k) <= 0) {
            // ★ 2026-12-23：消费卡 exec 遥测缺失（gqe 未就绪/关闭 ⇒ in.execMs 恒 0）时
            //   cons 表永远为空 ⇒ ConsProven 恒 false ⇒ 任何一次升档后都无法再降档
            //   （c3 真机：k=4 Ftail=44.8 足够 k=3，但 exec=0.00 导致永远降不下去）。
            //   遥测缺失时不做容量否决，交给 VERIFY（slip/out 预算 + UNDO/退避）兜底。
            return true;
        } else {
            return false;
        }
    }
    return p90 >= 0.0 && p90 <= (1.0 - cfg_.gamma_cons) * budget;
}
inline bool CeilingSelector::Feasible(int k) const {
    const double ft = Ftail();
    if (ft > 0.0 && supN_ >= cfg_.supply_min_samples &&
        k * ft < cfg_.target_fps * (1.0 + cfg_.eps_sup)) { return false; }
    return ConsAllowedForUp(k);
}

inline void CeilingSelector::Feed(const Input& in, double now) {
    // 供给窗：时间窗 + 容量上限（紧凑数组按时间升序）
    // ★ V21e：无 producer 供给样本时，若 GPU-bound（busy_p90 ≥ frac·wall）→ 用 busy_p90 作供给帧时间
    double sup_ms = in.capFrameMs;
    // ★★ 2026-12-27：优先用 DXGK 每进程真实 GPU 忙时（引擎无关；不受限帧 wall 拉长 / 提交条数影响）
    if (in.gameGpuMs > 0.5) {
        sup_ms = in.gameGpuMs * ((cfg_.gpu_own_safety > 0.5) ? cfg_.gpu_own_safety : 1.0);
    }
    const bool gpu_auth = cfg_.gpu_busy_authoritative || in.gpuBusyAuthoritative;
    if (sup_ms <= 0.5 && in.gpuBusyP90Ms > 0.2 && (gpu_auth || in.gpuWallMs > 0.5)) {
        // ★ 2026-12-24：gpu-busy 只含游戏自身队列；加 producer CPU+encode 得真实 T_render
        const double render_ms = in.gpuBusyP90Ms + (in.prodCostValid ? in.prodCostMs : 0.0);
        if (gpu_auth || render_ms >= cfg_.gpu_bound_frac * in.gpuWallMs) {
            sup_ms = render_ms;
        }
    }
    if (sup_ms > 0.5 && sup_ms < 250.0) {
        if (supN_ >= kSupCap) {
            for (int i = 1; i < supN_; ++i) { sup_[i - 1] = sup_[i]; }
            supN_ = kSupCap - 1;
        }
        sup_[supN_++] = Sup{ sup_ms, now };
    }
    if (supN_ > 0) {
        int w = 0;
        for (int i = 0; i < supN_; ++i) {
            if (now - sup_[i].t <= cfg_.supply_window_ms) { sup_[w++] = sup_[i]; }
        }
        supN_ = w;
    }
    // 容量表：只记满速样本（低负载会低估 exec，V2b 教训）+ 暖机期不记（V9 4K 暖机高平台）
    if (!InWarmup(now) && in.execMs > 0.0 &&
        in.outFps >= cfg_.target_fps * cfg_.full_rate_frac) {
        const int k = (in.kApplied > 0) ? in.kApplied : curK_;
        if (k >= cfg_.kmin && k <= cfg_.kmax) {
            // ★ V18（真机实测）：容量表只记 GPU exec —— 真机 host submit 抖动很大
            //   （p90 可达 30~40ms，与 GPU 无关），把 prep+submit 计进容量表会误判"余量不足"。
            Cons& t = cons_[ClampIdx(k)];
            (void)in.ovhMs;
            t.v[t.head] = in.execMs;
            t.t[t.head] = now;
            t.head = (t.head + 1) % cfg_.cons_window;
            if (t.count < cfg_.cons_window) { ++t.count; }
        }
    }
}

inline void CeilingSelector::BeginChange(int nk, int kind, double now) {
    oldK_ = curK_;
    curK_ = nk;
    state_ = State::Transition;
    changeKind_ = kind;
    sinceEff_ = 0;
    verifyN_ = verifyBad_ = verifyGood_ = 0;
    verifyMiss_ = 0;
    sinceSteady_ = 0;
    underRun_ = 0;
    underFastRun_ = 0;
    execOverRun_ = 0;
    underSlowSinceMs_ = -1.0;
    downSinceMs_ = -1.0;
    consTightRun_ = 0;
    slipAccum_ = 0;
    slipWinN_ = 0;
    slipWinStartMs_ = -1.0;
    slipLowRun_ = 0;
    bandLowRun_ = 0;
    downOkMs_ = -1.0;
    (void)now;
}

// ★ V25：记一次降档失败（no-block 模式）—— retryK_/failCount_/retryFtail_/退避时刻。
//   注意 failCount_ 不再于超时解禁时清零 → 同一档连续失败退避 15→30→60→120→300s。
inline void CeilingSelector::NoteDownFail(double now) {
    if (cfg_.down_block) { return; }
    if (retryK_ == curK_) { ++failCount_; } else { retryK_ = curK_; failCount_ = 1; }
    retryFtail_ = Ftail();
    double d = cfg_.down_retry_base_ms;
    for (int i = 1; i < failCount_ && d < 300000.0; ++i) { d *= 2.0; }
    if (d > 300000.0) { d = 300000.0; }
    retryAtMs_ = now + d;
}

inline int CeilingSelector::Update(const Input& in) {
    reason_ = Reason::None;
    const double now = in.nowMs;
    nowMs_ = now;   // ★ 2026-12-27：容量表老化判断的当前时刻
    gpuGameMs_ = in.gameGpuMs;   // ★★ 2026-12-27：DXGK 真实 GPU 忙时（容量预算判据用）
    gpuOwnMs_ = in.ownGpuMs;
    if (tFirstMs_ < 0.0) { tFirstMs_ = now; }

    if (in.layoutReset) {
        ClearSupply();
        ClearCons();
        blockedK_ = 0; blockedFtail_ = 0.0; blockedAtMs_ = -1.0; failCount_ = 0; retryAtMs_ = -1.0; retryK_ = 0; retryFtail_ = 0.0;
        changeKind_ = 0;
        state_ = State::Init;
        tInitMs_ = now; totalBatches_ = 0;
        tFirstMs_ = now; warmJumpRun_ = 0;
        reason_ = Reason::Lifecycle;
        return curK_;
    }
    if (in.sceneEvent) {
        ClearSupply();
        blockedK_ = 0; blockedFtail_ = 0.0; blockedAtMs_ = -1.0; failCount_ = 0; retryAtMs_ = -1.0; retryK_ = 0; retryFtail_ = 0.0;
        reason_ = Reason::Lifecycle;
    }
    if (in.frozen) {
        // ★ V21l（真机菜单复现）：进入 FREEZE（1X/菜单）时旧场景的 DOWN_BLOCKED 证据已失效 ——
        //   一并清掉 blocked（原来只 ClearSupply），否则菜单前 blocked=5 会让回游戏后 6 永远降不下去。
        if (state_ != State::Freeze) {
            ClearSupply();
            changeKind_ = 0;
            blockedK_ = 0; blockedFtail_ = 0.0; blockedAtMs_ = -1.0; failCount_ = 0; retryAtMs_ = -1.0; retryK_ = 0; retryFtail_ = 0.0;
            slipLowRun_ = 0;
            bandLowRun_ = 0;
            state_ = State::Freeze;
            reason_ = Reason::Lifecycle;
        }
        return curK_;
    }
    if (state_ == State::Freeze) {
        state_ = State::Init;
        tInitMs_ = now; totalBatches_ = 0;
        tFirstMs_ = now; warmJumpRun_ = 0;
    }

    // ---------------- INIT ----------------
    if (state_ == State::Init) {
        if (tInitMs_ < 0.0) { tInitMs_ = now; totalBatches_ = 0; }
        Feed(in, now);
        ++totalBatches_;
        if ((now - tInitMs_ >= cfg_.init_ms) &&
            (totalBatches_ >= cfg_.init_min_batches)) {
            state_ = State::Steady;
        }
        curK_ = std::clamp(curK_, cfg_.kmin, cfg_.kmax);
        return curK_;
    }

    // ---------------- TRANSITION / VERIFY / UNDO ----------------
    if (state_ == State::Transition || state_ == State::Verify || state_ == State::Undo) {
        const int applied = (in.kApplied > 0) ? in.kApplied : curK_;
        if (applied != curK_) { return curK_; }        // 等待新 k 在批边界生效（q 批）
        if (state_ == State::Undo) {
            state_ = State::Steady;
            underRun_ = 0; underFastRun_ = 0; downSinceMs_ = -1.0;
            return curK_;
        }
        if (sinceEff_ < cfg_.transition_skip_batches) {
            ++sinceEff_;
            return curK_;                               // 过渡跳过：不喂估计器
        }
        if (state_ == State::Transition) {
            if (cfg_.verify_skip) {
                state_ = State::Steady;
                reason_ = Reason::Accept;
                sinceSteady_ = 0;
                if (changeKind_ < 0) { downOkMs_ = now; }
                return curK_;
            }
            state_ = State::Verify;
            verifyN_ = verifyBad_ = verifyGood_ = 0;
    verifyMiss_ = 0;
    sinceSteady_ = 0;
        }
        // ★ V15：out 窗口没 settle（k 变更后仍含旧档翻转）→ 本批不判校验（暂停计数）
        if (!in.outSettled) { return curK_; }
        ++verifyN_;
        // ★ V21i：用**带符号** slip 净和（批边界采样有 ±1 噪声；只加正数会把噪声累成假缺帧 →
        //   out=120 也会 verify 失败/undo，如 run 012623 的 5→4 被误撤销）。
        verifyMiss_ += in.slipVblanks;
        // ★ V22：缺帧预算（允许 ≤ verify_miss_frac 的偶发重复帧；至少容忍 1 帧）
        const int expected = verifyN_ * curK_;
        int budget = static_cast<int>(std::ceil(cfg_.verify_miss_frac * static_cast<double>(expected)));
        if (budget < 1) { budget = 1; }
        // ★ V23（VRR 区间）：校验同时卡区间下界（verify_tol 之前是死配置）；
        //   输出掉出带（out < band_lo*(1−verify_tol)，降到 ~112 以下）就算失败 → UNDO
        const bool outInBand = (in.outFps > 0.0) &&
                               (in.outFps >= cfg_.band_lo_fps * (1.0 - cfg_.verify_tol));
        // ★ 2026-12-28：verify_by_exec 口径 —— 只验“消费卡能否按节拍吐出 k 帧”：
        //   每批 execMs 必须 ≤ (1−γ)·tick（+ 不 starve）；不看 out_fps / slip（FrameStatistics 不可靠）。
        const double vBudgetMs = static_cast<double>(curK_) * 1000.0 / cfg_.target_fps;
        const bool vExecOk = !(in.execMs > 0.0) ||
                             (in.execMs <= (1.0 - cfg_.gamma_cons) * vBudgetMs);
        //   exec 口径时 out 由 host 喂「名义输出 = 输入率×k」（不用 flip 计数），因此 outInBand 仍有效：
        //   k 太小（如 k=3 输入只 32fps → 96）会被 outInBand 挡住；剩余条件只加 exec 是否装得下 tick。
        const bool good = cfg_.verify_by_exec
                              ? (outInBand && !in.starved && vExecOk)
                              : (outInBand && !in.starved && (verifyMiss_ <= budget));
        (void)expected;
        if (good) { ++verifyGood_; } else { ++verifyBad_; }
        if (verifyN_ >= cfg_.verify_batches) {
            if (changeKind_ < 0) {
                if (verifyBad_ == 0 && verifyGood_ > 0) {
                    state_ = State::Steady;
                    reason_ = Reason::Accept;
                    // ★ V25：降档成功 → 清退避记录，并记下成功时刻（后续短命回退也算失败）
                    // ★ 2026-12-28（PRAGMATA 3↔4↔5）：**只清「这次降到的这一档」自己的失败记录**。
                    //   别的档降成功（如 5→4）不应把 k=3 的失败退避清掉 —— 否则 3→4 undo 后
                    //   1~2s 就被 5→4 accept 清零，k=3 每几秒又试一次（每次 ~0.8s 输出掉到 114）。
                    if (retryK_ == curK_) {
                        retryK_ = 0; retryFtail_ = 0.0; failCount_ = 0; retryAtMs_ = -1.0;
                    }
                    downOkMs_ = now;
                } else {
                    if (cfg_.down_block) {
                        blockedK_ = curK_;
                        blockedFtail_ = Ftail();
                        blockedAtMs_ = now;
                    } else {
                        // ★ V21n/V25：失败退避（不是长期封锁）：base×2^(n−1)，上限 300s
                        NoteDownFail(now);
                    }
                    curK_ = oldK_;
                    state_ = State::Undo;
                    changeKind_ = 0;
                    sinceEff_ = 0;
                    reason_ = Reason::Undo;
                }
            } else {
                state_ = State::Steady;
                reason_ = Reason::Accept;
            }
            underRun_ = 0; underFastRun_ = 0; downSinceMs_ = -1.0;
        }
        return curK_;
    }

    // ---------------- STEADY ----------------
    // ★ V19：out 窗口没 settle（刚换档/撤销后重建期，含旧档翻转）→ 不判任何触发，
    //   否则撤销后看到的低 out 会立刻触发 under 升档 → 来回振荡（真机 PBZ 实测）。
    if (!in.outSettled) {
        underRun_ = 0; underFastRun_ = 0; consTightRun_ = 0;
        slipAccum_ = 0; slipWinN_ = 0; slipWinStartMs_ = -1.0;
    slipBurstRun_ = 0;
        slipLowRun_ = 0;
        bandLowRun_ = 0;
        downSinceMs_ = -1.0;
        return curK_;
    }
    Feed(in, now);
    // ★ V21n/V25：no-block 退避 —— 供给改善/supplyFresh 才清记录；**到期只解禁重试**
    //   （见下方 retryBlock），failCount_ 保留 → 同一档连续失败退避 15→30→60→120→300s
    //   （旧代码到期把 retryK_/failCount_ 一起清零 → 每 15s 重试一次，真机 8 次失败探测/193s）。
    if (cfg_.down_block == false && retryK_ != 0) {
        const double ftNow0 = Ftail();
        const bool better0 = retryFtail_ > 0.0 && ftNow0 >= retryFtail_ * 1.05;
        if (better0 || in.supplyFresh) {
            retryK_ = 0; retryFtail_ = 0.0; failCount_ = 0; retryAtMs_ = -1.0;
        }
    }
    ++sinceSteady_;
    if (sinceSteady_ <= cfg_.settle_batches) {
        underRun_ = 0; underFastRun_ = 0; consTightRun_ = 0;
        slipAccum_ = 0; slipWinN_ = 0; slipWinStartMs_ = -1.0;
    slipBurstRun_ = 0;
        slipLowRun_ = 0;
        bandLowRun_ = 0;
        downSinceMs_ = -1.0;
        return curK_;
    }
    if (blockedK_ != 0) {
        const double ftNow = Ftail();
        if (!cfg_.down_block && retryK_ != 0) {
            // ★ V21n：退避到点，或供给比失败时提升 ≥5%，即清零重试记录（激进降档）
            const bool better = retryFtail_ > 0.0 && ftNow >= retryFtail_ * 1.05;
            if ((retryAtMs_ >= 0.0 && now >= retryAtMs_) || better || in.supplyFresh) {
                retryK_ = 0; retryFtail_ = 0.0; failCount_ = 0; retryAtMs_ = -1.0;
            }
        } else if (cfg_.down_block) {
            const bool better = blockedFtail_ > 0.0 &&
                                ftNow >= blockedFtail_ * (1.0 + cfg_.unblock_gain);
            if (better ||
                (cfg_.block_retry_ms > 0.0 && blockedAtMs_ >= 0.0 &&
                 (now - blockedAtMs_) >= cfg_.block_retry_ms)) {
                blockedK_ = 0; blockedFtail_ = 0.0; blockedAtMs_ = -1.0; failCount_ = 0; retryAtMs_ = -1.0; retryK_ = 0; retryFtail_ = 0.0;
            }
        }
    }

    const double target = cfg_.target_fps;
    // ★ V23（VRR 区间）：对外输出的判定统一用 band_lo（= target 默认，120Hz→116）
    const double bandLo = cfg_.band_lo_fps;
    const double ft = Ftail();
    const bool supplyValid = (ft > 0.0 && supN_ >= cfg_.supply_min_samples);
    // ★ 2026-12-28：k 只由 gpu_busy 决定（唯一依赖）
    if (cfg_.gpu_busy_only) {
        if (!supplyValid) { return curK_; }   // 没有 gpu_busy 样本：不动
        int want = static_cast<int>(std::ceil(cfg_.target_fps / ft - 1e-9));
        if (want < cfg_.kmin) { want = cfg_.kmin; }
        if (want > cfg_.kmax) { want = cfg_.kmax; }
        if (want > curK_) {
            downSinceMs_ = -1.0;
            BeginChange(want, +1, now);
            trig_ = "gpuup";
            reason_ = Reason::Up;
            return curK_;
        }
        if (want < curK_) {
            if (downSinceMs_ < 0.0) { downSinceMs_ = now; }
            if ((now - downSinceMs_) >= cfg_.dwell_down_ms) {
                downSinceMs_ = -1.0;
                BeginChange(want, -1, now);
                trig_ = "gpudown";
                reason_ = Reason::Down;
            }
            return curK_;
        }
        downSinceMs_ = -1.0;
        return curK_;
    }

    // 0.5) ★ V21j：升档快速触发（真机 013345 实测：out 从 120 掉到 <106 才触发，滞后 ~0.25s/丢 4 帧）
    //   观测：首批正 slip（≥2）或连续 2 批 slip>0 ⇒ 立即升档（不等 out<92% 窗口）
    if (in.slipVblanks > 0) { ++slipBurstRun_; } else { slipBurstRun_ = 0; }
    // ★ V21n：slipfast 必须叠加「短窗输出也偏低」（outShot<99% target）或 starved 或单批 slip≥3，
    //   否则 ±1 采样噪声（真机 5.9% 批出现 +1）会误触发 → 5↔6 乒乓（run 023050: 108 次/2min）。
    // ★ V24：短窗判据从 99% 放宽到 (1−under_short_frac)=95% 带下界 —— 带内轻微欠供不触发升档。
    // ★ V25（带内不升档补全）：短窗/slip 证据还要叠加「长窗已出带（underOut）」或「短窗深跌
    //   （< bandLo*(1−under_short_deep_frac)）」—— 否则 k=3 稳在 120 时一帧晚 ~3ms 代价的
    //   批（短窗瞬时 ~103）就会把 k 拉回 4（真机 4 次/193s）。
    // ★ 2026-12-28（PRAGMATA 4→5 假升档）：`outBelowBand`（slip 证据门）与 `underOutNow`（欠供）
    //   旧实现 outBelowBand=bandLo(116) 而 underOutNow=bandLo*(1−under_frac)=114.84（under_frac=0.01）
    //   → 真机 1s 瞬时跌到 114.3~114.5（GPU 还是 SLACK、只是一批迟到 take 20ms）就命中
    //   slipfast(slip≥3 && outBelowBand) / under 把 k 顶到 5、6；而 verify 允许到
    //   bandLo*(1−verify_tol)≈112.5 → 升档判据比降档校验还严 0.3%，必然 3↔4↔5 抖。
    //   新增 Config::band_edge_frac（默认 0 = 旧行为 bandEdge=bandLo）；env MGPU_K_CEIL_UNDER_FRAC
    //   同时设置 under_frac 与 band_edge_frac（PRAGMATA 0.03 → 两者都按 112.5 判）。
    const double bandEdge = bandLo * (1.0 - cfg_.band_edge_frac);
    const bool outBelowBand = (in.outFps > 0.0) && (in.outFps < bandEdge);
    // ★★ 2026-12-27：连续出带批数（proactive slip 与 slipfast 共用 slip_fast_hold 的“持续证据”要求）
    if (outBelowBand) { ++bandLowRun_; } else { bandLowRun_ = 0; }
    const bool underOutNow = (in.outFps > 0.0) && (in.outFps < bandLo * (1.0 - cfg_.under_frac));
    // ★ 2026-12-28：under_slow_ms>0 时，名义输出出带要**持续**才有效（换档爬升期不算欠供：
    //   降 k 后游戏从旧限帧爬到新限帧约 0.5s，outSel 110→120；gpu_busy 在爬升中基本不变）
    if (underOutNow) { if (underSlowSinceMs_ < 0.0) { underSlowSinceMs_ = now; } }
    else { underSlowSinceMs_ = -1.0; }
    const bool underOutSlow = underOutNow &&
        ((cfg_.under_slow_ms <= 0.0) || (underSlowSinceMs_ >= 0.0 &&
         (now - underSlowSinceMs_) >= cfg_.under_slow_ms));
    // ★ 2026-12-28：verify_by_exec —— exec 超预算（我们吐不出 k 帧）才算过载
    const double curBudgetMs = static_cast<double>(curK_) * 1000.0 / cfg_.target_fps;
    const bool execOver = (in.execMs > 0.0) && (in.execMs > (1.0 - cfg_.gamma_cons) * curBudgetMs);
    if (execOver) { ++execOverRun_; } else { execOverRun_ = 0; }
    const bool shortLow = (in.outFpsShort > 0.0) &&
                          (in.outFpsShort < bandLo * (1.0 - cfg_.under_short_frac));
    const bool shortDeep = (in.outFpsShort > 0.0) &&
                           (in.outFpsShort < bandLo * (1.0 - cfg_.under_short_deep_frac));
    const bool shortTrig = shortLow && (!cfg_.band_gate_short || underOutSlow || shortDeep);
    // ★ 2026-12-27（RE Engine PRAGMATA）：连续欠供窗口计数 —— slip_fast_hold>1 时
    //   (shortTrig||starved) 必须持续这么多窗才让 slipfast 升档（单个迟到批不再永久 +1 档）。
    if (shortTrig || in.starved) { ++slipLowRun_; } else { slipLowRun_ = 0; }
    const bool lowHoldOk = (slipLowRun_ >= cfg_.slip_fast_hold);
    // ★ V25：down 之后 ≤ down_short_ms 内被拉回 → 也算一次降档失败（记退避）
    const bool shortDownFail = (!cfg_.down_block) && (changeKind_ < 0) && (downOkMs_ >= 0.0) &&
                               ((now - downOkMs_) <= cfg_.down_short_ms);
    if (!InWarmup(now) && curK_ < cfg_.kmax &&
        (in.slipVblanks >= cfg_.slip_fast_trigger || slipBurstRun_ >= 2) &&
        (((shortTrig || in.starved) && lowHoldOk) ||
         (in.slipVblanks >= 3 && (!cfg_.band_gate_short || outBelowBand || shortDeep)))) {
        int nk = curK_ + 1;
        // ★ V21k：按当前 out 估算所需档（严重欠供直接跨档，避免 +1 后仍不够、等 verify 16 批继续丢帧）
        if (in.outFps > 0.0 && in.outFps < bandLo) {
            const int est = static_cast<int>(std::ceil(
                static_cast<double>(curK_) * bandLo / in.outFps - 1e-9));
            if (est > nk) { nk = est; }
            if (nk > cfg_.kmax) { nk = cfg_.kmax; }
        }
        while (nk <= cfg_.kmax && !ConsAllowedForUp(nk)) { ++nk; }
        if (nk <= cfg_.kmax) {
            slipBurstRun_ = 0;
            slipLowRun_ = 0;
            bandLowRun_ = 0;
            if (shortDownFail) { NoteDownFail(now); }
            BeginChange(nk, +1, now);
            trig_ = "slipfast";
            reason_ = Reason::Up;
            return curK_;
        }
    }

    // 0) ★ V10 暖机跳档：暖机期欠供直接跳 kmax（安全方向：输出顶满优先；
    //    避免 4K 满速 k4→k5→k6 逐档爬期间每档都欠供丢 vblank）
    if (InWarmup(now) && curK_ < cfg_.kmax) {
        const bool underJ = in.starved ||
            ((in.outFps > 0.0) && (in.outFps < bandLo * (1.0 - cfg_.warmup_under_frac))) ||
            ((in.outFpsShort > 0.0) && (in.outFpsShort < bandLo * (1.0 - cfg_.warmup_under_frac)));
        if (underJ) { ++warmJumpRun_; } else { warmJumpRun_ = 0; }
        if (warmJumpRun_ >= cfg_.warmup_jump_batches) {
            // ★ V16b：按欠供比例估算所需档 (ceil(curK·target/out))，不再一律跳 kmax
            int nk = cfg_.kmax;
            if (in.outFps > 0.0) {
                const double need = static_cast<double>(curK_) * target / in.outFps;
                int est = static_cast<int>(std::ceil(need - 1e-9));
                if (est < curK_ + 1) { est = curK_ + 1; }
                if (est < nk) { nk = est; }
            }
            while (nk > curK_ && !ConsAllowedForUp(nk)) { --nk; }
            if (nk > curK_) {
                warmJumpRun_ = 0;
                BeginChange(nk, +1, now);
                trig_ = "warmjump";
                reason_ = Reason::Up;
                return curK_;
            }
        }
    } else {
        warmJumpRun_ = 0;
    }

    // 1) 欠供 → 升档（快速；安全方向）
    //   ★ V23（VRR 区间）：区间下界 = bandLo（120Hz→116）。out < 116*(1−1%) 才算欠供 → 升档回带；
    //     带内 116~120 不动作（既不升也不因 5% 容差把 111~116 当"贴顶"）。
    const bool underOut = underOutSlow;
    // ★ V24/V25：短窗欠供 = shortTrig（under_short_frac 放宽 + 带内不升档补全：需长窗出带或短窗深跌）
    const bool underShort = shortTrig;
    const bool underCap = supplyValid && (curK_ * ft < target * (1.0 - 0.02));
    if (in.starved || underOut || underShort) { ++underFastRun_; } else { underFastRun_ = 0; }
    if (in.starved || underOut || underCap) { ++underRun_; } else { underRun_ = 0; }
    if ((underRun_ >= cfg_.up_trigger_batches ||
         underFastRun_ >= cfg_.under_fast_batches) && curK_ < cfg_.kmax) {
        int nk = curK_ + 1;
        if (in.outFps > 0.0 && in.outFps < bandLo) {
            const int est = static_cast<int>(std::ceil(
                static_cast<double>(curK_) * bandLo / in.outFps - 1e-9));
            if (est > nk) { nk = est; }
            if (nk > cfg_.kmax) { nk = cfg_.kmax; }
        }
        while (nk <= cfg_.kmax && !ConsAllowedForUp(nk)) { ++nk; }
        if (nk <= cfg_.kmax) {
            if (shortDownFail) { NoteDownFail(now); }
            BeginChange(nk, +1, now);
            trig_ = "under";
            reason_ = Reason::Up;
            return curK_;
        }
    }

    // 1.5) ★ V13：主动升档（帧不丢时绝不升；丢帧交给 FG 性能优化处理）
    //   · slip 证据（实测 ΔRefresh>k，贴顶时才算）：窗口内累计 ≥ slip_trigger → 升档
    //   · 余量兜底（gamma_cons，默认 5%）：只拦"明显过载"档（p90 > (1−γ)·budget 连续 up_trigger_batches 批）
    if (cfg_.proactive_mode != 0 && !InWarmup(now) && curK_ < cfg_.kmax) {
        // ★ V24：slip 窗口在"有 out 观测"时都累计（原来要求 out≥bandLo 才记）；
        //   带内轻微欠供（out 略跌）时也要能攒出证据，等真跌出带下界时立刻能判。
        const bool outMeas = (in.outFps > 0.0);
        if (outMeas) {
            if (slipWinStartMs_ < 0.0) { slipWinStartMs_ = now; slipAccum_ = 0; slipWinN_ = 0; }
            if ((now - slipWinStartMs_) > cfg_.slip_window_ms) {
                slipWinStartMs_ = now; slipAccum_ = 0; slipWinN_ = 0;
            }
            slipAccum_ += in.slipVblanks;    // 带符号求和：批边界 ±1 噪声会抵消，真丢帧只会单向累积
            ++slipWinN_;
            if (slipAccum_ < -4) { slipAccum_ = -4; }
        }
        bool wantUp = false;
        const char* why = "-";
        // ★ V24（VRR 带容忍）：slip 升档只在 out 已跌出带下界（out < bandLo）时才算 ——
        //   真机 k=3 满负荷：out=120.8（带内）时 3s 窗口 slip 就到阈值 → 旧逻辑立刻升回 k=4。
        const bool slipOutBelow = outMeas && (in.outFps < bandLo);
        if (cfg_.proactive_mode == 1 && slipWinN_ >= 8 && slipAccum_ >= cfg_.slip_trigger &&
            static_cast<double>(slipAccum_) >=
                cfg_.slip_lost_frac * static_cast<double>(slipWinN_) * static_cast<double>(curK_) &&
            (!cfg_.slip_needs_out_below_band || slipOutBelow) &&
            bandLowRun_ >= cfg_.slip_fast_hold) {
            wantUp = true; why = "slip";
        }
        if (!wantUp && ConsSamples(curK_) >= cfg_.cons_min_samples) {
            const double p90 = ConsP90(curK_);
            const double budget = static_cast<double>(curK_) * 1000.0 / target;
            const bool tight = (p90 > 0.0) && (p90 > (1.0 - cfg_.gamma_cons) * budget);
            if (tight) { ++consTightRun_; } else { consTightRun_ = 0; }
            if (consTightRun_ >= cfg_.up_trigger_batches) {
                wantUp = true;
                if (strcmp(why, "-") == 0) { why = "margin"; }
            }
        } else if (!wantUp) {
            consTightRun_ = 0;
        }
        if (wantUp) {
            int nk = curK_ + 1;
            while (nk <= cfg_.kmax && !ConsAllowedForUp(nk)) { ++nk; }
            if (nk <= cfg_.kmax) {
                consTightRun_ = 0;
                slipAccum_ = 0; slipWinN_ = 0; slipWinStartMs_ = -1.0;
                slipBurstRun_ = 0;
                slipLowRun_ = 0;
                bandLowRun_ = 0;
                if (shortDownFail) { NoteDownFail(now); }
                BeginChange(nk, +1, now);
                trig_ = why;
                reason_ = Reason::Up;
                return curK_;
            }
        }
    } else {
        consTightRun_ = 0;
    }

    // 2) 降档候选：证据（供给尾部余量 + 容量实测）+ 当前贴顶 + dwell
    // ★ V25：退避只按时间窗口拦重试（到期即解禁，failCount_ 保留 → 退避指数增长）
    const int cand = curK_ - 1;
    const bool retryBlock = (retryK_ == cand) && (retryAtMs_ >= 0.0) && (now < retryAtMs_);
    if (cand >= cfg_.kmin && blockedK_ != cand && !retryBlock) {
        // ★★ 2026-12-27（单卡 FG 自动档的正确形态）：降档**不靠测量游戏 GPU 忙时**，而是
        //   “闭环试探 + 验证 + 退避”（AIMD / probe&verify）：稳定贴顶就试 k−1，verify 失败
        //   → UNDO + 指数退避（NoteDownFail，15→30→60→120→300s）。
        //   supply（若恰好测到）只当**否决**：明确不足才不试；测不到（F_tail=0）不再阻断试探。
        const bool supplyOk = (!supplyValid) || (cand * ft >= target * (1.0 + cfg_.eps_down));
        const bool consOk = ConsProven(cand);
        const bool outTop = (in.outFps > 0.0) &&
                            (in.outFps >= bandLo * cfg_.top_frac) && !in.starved;
        if (supplyOk && consOk && outTop) {
            if (downSinceMs_ < 0.0) { downSinceMs_ = now; }
            if (now - downSinceMs_ >= cfg_.dwell_down_ms) {
                BeginChange(cand, -1, now);
                trig_ = "down";
                reason_ = Reason::Down;
                return curK_;
            }
        } else {
            downSinceMs_ = -1.0;
        }
    } else {
        downSinceMs_ = -1.0;
    }
    return curK_;
}

inline CeilingSelector::CeilingSelector(Config cfg) { Configure(cfg); }
inline CeilingSelector::CeilingSelector() { Configure(Config{}); }

}  // namespace mgpu::fg
