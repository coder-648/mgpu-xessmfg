// ============================================================================
//  mgpu_xessmfg / runtime / batch_scheduler.h
//
//  **消费端批调度纯逻辑**（25_CONSUMER_SCHEDULE 的 25.4 节）：
//  “波动输入 + 固定倍率 k + VRR”的核心规则，与 Win32/D3D 无关，可 Linux 单测。
//
//  规则：
//    gate_i     = last_start + max(last_D, k / C_max)      // 不重叠 + 不超供
//    s_i        = max(gate_i, ready_head_arrival, now)     // 紧跟输入
//    D_i        = clamp(est_W, k / C_max, k / C_min)       // 告诉 XeFG 的铺开时长
//    est_W      = clamp(raw_W, 0.5*ema, 1.5*ema)（ema 来自 producer 计数）
//
//  关键纪律（过去反复踩的坑）：
//    · 速率估计只能来自 producer，**不得**读自己的 present/acquire 间隔；
//    · 单次异常间隔不得写进 gate（否则会锁在低频）；
//    · 没有新输入就 starve（VRR 面板保持上一帧），不补重复帧。
// ============================================================================
#pragma once
#include <cstdint>

namespace mgpu::fg {

struct BatchSchedulerConfig {
    double   c_max_hz = 120.0;   // 面板最大刷新率
    double   c_min_hz = 48.0;    // VRR 下沿
    uint32_t kmin     = 2u;
};

struct BatchInput {
    uint64_t now_us          = 0;
    bool     frame_ready     = false;  // 队头批已准备好（fence 完成）
    double   input_ema_ms    = 0.0;    // producer 计数差分的输入间隔（>0）
    double   raw_w_ms        = 0.0;    // 本批原始输入间隔（0 = 未知）
    uint32_t k               = 2u;     // 本批帧数（interp+1）
    double   grid_ms         = 0.0;    // 消费端 vblank 网格（8.33ms@120）；0=不启用提前容差
};

struct BatchDecision {
    bool     present           = false;
    bool     starve            = false;  // gate 已到但队列空（VRR：跳过本拍）
    uint64_t wait_until_us     = 0;      // now<gate 时应等待到的时刻
    double   frame_render_ms   = 0.0;    // 本批应告诉 XeFG 的铺开时长
    double   gate_ms           = 0.0;
    double   est_w_ms          = 0.0;
};

class BatchScheduler {
public:
    explicit BatchScheduler(BatchSchedulerConfig cfg = BatchSchedulerConfig{}) : cfg_(cfg) {}

    void reset(uint64_t now_us) {
        last_start_us_ = now_us;
        last_D_ms_     = 0.0;
        started_       = false;
    }

    // k 变化是事件：立即重建批链（下一批只受 k/C_max 下限约束）。
    void set_k(uint32_t k) {
        if (k < cfg_.kmin) { k = cfg_.kmin; }
        last_D_ms_ = min_gap_ms(k);
        k_ = k;
    }

    void on_present(uint64_t start_us, double D_ms) {
        last_start_us_ = start_us;
        last_D_ms_     = D_ms;
        started_       = true;
    }

    BatchDecision step(const BatchInput& in) {
        BatchDecision d;
        uint32_t k = in.k < cfg_.kmin ? cfg_.kmin : in.k;
        const double min_gap = min_gap_ms(k);

        // gate：只保证“不超供/不重叠到最小 vblank 网格”（k/C_max）。
        // 不再把上一批的 D 当作硬门：输入抖动 ±0.5ms 时，用 last_D 做门会
        // 把这一帧整批推迟到下一个输入（50ms 空洞）——观感上就是卡顿。
        // 允许 ≤1 个抖动的少量重叠，交给 XeFG 的 pacer 处理；flip/merge 由
        // flip_hz vs present×frames 监控。
        double gate_ms = static_cast<double>(in.now_us) / 1000.0;
        if (started_) {
            const double last_start_ms = static_cast<double>(last_start_us_) / 1000.0;
            gate_ms = last_start_ms + min_gap;
        }
        d.gate_ms = gate_ms;

        if (!in.frame_ready) {
            // 到点没有可呈现的批：VRR 语义下跳过（面板保持上一帧）。
            const double now_ms0 = static_cast<double>(in.now_us) / 1000.0;
            if (now_ms0 >= gate_ms) { d.starve = true; }
            else { d.wait_until_us = static_cast<uint64_t>(gate_ms * 1000.0); }
            return d;
        }
        const double now_ms = static_cast<double>(in.now_us) / 1000.0;
        // 提前容差：消费循环按 vblank 网格（~8.33ms）跑，而 gate 是 25.0ms（k=3@120）。
        // 若卡死要求 now>=gate，输入晚到 0.5ms 就会错过本拍，整整推迟一个 vblank
        // （8.33ms）→ 输入 40fps 时 present 只有 ~31fps、out≈95。允许在 gate 前
        // 最多 0.75 个网格内提前呈现（新输入已就绪，不会重复出旧帧）。
        const double slack_ms = (in.grid_ms > 0.1) ? (0.75 * in.grid_ms) : 0.0;
        if (now_ms + slack_ms < gate_ms) {
            d.wait_until_us = static_cast<uint64_t>(gate_ms * 1000.0);
            return d;
        }

        // 本批铺开时长：D 只跟随 producer 的平滑输入估计（ema），不再采信单次 raw_w：
        // raw_w 来自 1ms 分辨率 qpc，晚到/跳帧会给出 30~50ms 尖峰，把 3X 铺成 30ms
        // → 输出 ~100Hz 且抖动。单次值仅在还没有 ema 时兜底。
        // D 的来源：优先“真实输入间隔”（本批 producer qpc 差）；没有时退回 ema。
        // 真实间隔只做 0.85~1.4×min_gap 的窄夹（1ms 量化 + 晚到尖峰不外推）。
        double est = (in.raw_w_ms > 0.1) ? in.raw_w_ms
                                        : ((in.input_ema_ms > 0.1) ? in.input_ema_ms : min_gap);
        if (in.raw_w_ms > 0.1) {
            // 真实值：直接用相邻 publication 的真实间隔，不做任何 clamp/平滑。
            est = in.raw_w_ms;
        } else if (in.input_ema_ms > 0.1) {
            // D 就是“这一批 k 帧在面板上占多久”：恒等于 k/C_max。
            // 实测：用“已 Present 的 publication 间隔”当 D 会形成负反馈
            // （ps 低 → 间隔测量变大 → D 变大 → out 更低，锁在 48~53）。
            if (est < min_gap * 0.95) { est = min_gap * 0.95; }
            if (est > min_gap * 1.05) { est = min_gap * 1.05; }
        }
        const double vrr_hi = (cfg_.c_min_hz > 1.0) ? (k * 1000.0 / cfg_.c_min_hz) : min_gap;
        if (est < min_gap) { est = min_gap; }
        if (est > vrr_hi)  { est = vrr_hi; }

        d.present         = true;
        d.frame_render_ms = est;
        d.est_w_ms        = est;
        return d;
    }

    uint32_t k() const { return k_; }
    double last_D_ms() const { return last_D_ms_; }
    uint64_t last_start_us() const { return last_start_us_; }
    bool started() const { return started_; }

private:
    double min_gap_ms(uint32_t k) const {
        const double c = (cfg_.c_max_hz > 1.0) ? cfg_.c_max_hz : 120.0;
        return static_cast<double>(k) * 1000.0 / c;
    }

    BatchSchedulerConfig cfg_{};
    uint32_t k_            = 2u;
    uint64_t last_start_us_ = 0;
    double   last_D_ms_     = 0.0;
    bool     started_       = false;
};

}  // namespace mgpu::fg
