// ============================================================================
//  mgpu_xessmfg / metrics / telemetry.h
//
//  §10 监控/量化体系（可移植，header-only）：
//   · Counters：单调计数器（单写者）。
//   · Hist：log2(µs) 直方图（复用 mgpu::DfLinkHist 的桶语义）。
//   · EventRing：定长事件环（带时间戳/级别/类别，崩溃安全 POD）。
//   · Telemetry：聚合 + 一行 JSONL（统一 schema，便于 A/B 对照与分析工具）。
//
//  GPU 时间戳（producer frame_begin/end、consumer copy/tag/present）由 Windows 侧
//  采集后填入 cpu 段；本层不依赖 D3D12，故可在 Linux 单测。
// ============================================================================
#pragma once
#include <cstdint>
#include <cstdio>
#include <string>
#include <cstring>
#include "mgpu_shared.h"   // mgpu::DfLinkHist

namespace mgpu::fg {

// ---------------------------------------------------------------- L0 计数器
struct Counters {
    uint64_t frames_in = 0, frames_pub = 0, frames_cons = 0, frames_present = 0;
    uint64_t drops = 0, overrun = 0, no_slot = 0;
    uint64_t tag_ok = 0, tag_fail = 0;
    uint64_t xefg_frames_presented = 0;
    int32_t  xefg_result = 0;
    uint32_t pace_state = 0, k = 1, refresh_hz = 0;
    uint64_t acc_p50_us = 0, acc_p90_us = 0, tick_us = 0;
    uint32_t out_hz = 0;                 // 实际输出率（呈现侧，四舍五入）
    uint64_t drop_oldest = 0, skip_empty = 0, reuse_hold = 0;
    uint64_t pair_exact = 0, pair_noslot = 0, pair_dup = 0, pair_ambig = 0;
    uint32_t pair_exact_pct = 0;         // pair_exact / pair_total（0..100）
    uint64_t pub_seq = 0, presented_seq = 0;
    // 26_CONSUMER_V2 §26.5：producer credit（`MGPU_CREDIT=1` 才非零）
    uint64_t credit_stall = 0, credit_waits = 0;
    uint32_t credit_inflight = 0, credit_wait_us = 0;
    // 33：会话相位（生产者侧，每秒一行）—— 便于离线出"相位时间轴"。
    uint32_t sess_phase = 0;      // 0 Boot 1 Standalone 2 Attached 3 ConnectedRun
    uint32_t sess_settling = 0;   // 1 = 正在过渡（pending != phase）
    uint32_t sess_engage = 0;     // 1 = Attached||ConnectedRun（限帧/拷贝允许）
};

// ---------------------------------------------------------------- L2 事件环
enum class EvLevel : uint8_t { Info = 0, Warn = 1, Error = 2 };

// 事件类别码（与 schema/工具约定一致）
enum EvCode : uint32_t {
    kEvSessionReset = 1, kEvSlotReuse = 2, kEvDeviceRemoved = 3, kEvTagFail = 4,
    kEvXellInit = 5, kEvArchSpoof = 6, kEvCapShift = 7, kEvDropOldest = 8,
    kEvOverrun = 9, kEvPairMiss = 10, kEvXefgResult = 11, kEvCreditStall = 12,
    // 33：会话相位过渡（生产者侧时间轴；destination 即"提交到哪个相位"）
    kEvSessStandalone = 13, kEvSessAttached = 14, kEvSessConnected = 15, kEvSessDetach = 16,
};

struct Ev {
    uint64_t t_us = 0;
    uint32_t code = 0;
    uint8_t  level = 0;
    uint8_t  _pad[3] = { 0, 0, 0 };
};

class EventRing {
public:
    static constexpr uint32_t kCap = 256;
    void push(uint64_t t_us, uint32_t code, EvLevel lvl) {
        buf_[head_] = Ev{ t_us, code, static_cast<uint8_t>(lvl), { 0, 0, 0 } };
        head_ = (head_ + 1u) % kCap;
        if (count_ < kCap) { ++count_; }
    }
    uint32_t size() const { return count_; }
    // i=0 为最旧；越界返回 false。
    bool at(uint32_t i, Ev& out) const {
        if (i >= count_) { return false; }
        const uint32_t start = (head_ + kCap - count_) % kCap;
        out = buf_[(start + i) % kCap];
        return true;
    }
    void clear() { head_ = 0; count_ = 0; }
    // P5-2：崩溃安全导出 —— 逐行 JSONL 追加并 fflush（只读，不改环内容）。
    void write_lines(std::FILE* f, uint64_t session) const {
        if (f == nullptr) { return; }
        for (uint32_t i = 0; i < count_; ++i) {
            Ev e{};
            if (!at(i, e)) { continue; }
            std::fprintf(f, "{\"session\":%llu,\"t_us\":%llu,\"ev\":%u,\"level\":%u}\n",
                         static_cast<unsigned long long>(session),
                         static_cast<unsigned long long>(e.t_us), e.code,
                         static_cast<unsigned>(e.level));
        }
        std::fflush(f);
    }

private:
    Ev       buf_[kCap]{};
    uint32_t head_ = 0;
    uint32_t count_ = 0;
};

// ---------------------------------------------------------------- 聚合 + JSONL
struct Telemetry {
    Counters  c{};
    mgpu::DfLinkHist present_interval{};   // µs
    mgpu::DfLinkHist copy_wait{};          // µs
    mgpu::DfLinkHist pair_latency{};       // µs
    mgpu::DfLinkHist tag_to_present{};     // µs
    uint32_t  gpu_busy_p50_us = 0, gpu_period_p50_us = 0;
    uint32_t  cap_lo_hz = 0, cap_hi_hz = 0;
    EventRing events{};

    // 生成一行 JSONL（键见 §10.4；缺省用 0）。t_ms = 会话内毫秒。
    std::string to_json_line(uint64_t session, uint64_t t_ms) const {
        char b[1280];
        std::snprintf(b, sizeof(b),
            "{\"session\":%llu,\"t_ms\":%llu,"
            "\"frames_in\":%llu,\"frames_pub\":%llu,\"frames_cons\":%llu,\"frames_present\":%llu,"
            "\"drops\":%llu,\"overruns\":%llu,\"no_slot\":%llu,"
            "\"pace_state\":%u,\"k\":%u,\"refresh_hz\":%u,"
            "\"sess_phase\":%u,\"sess_settling\":%u,\"sess_engage\":%u,"
            "\"acc_p50_us\":%llu,\"acc_p90_us\":%llu,\"tick_us\":%llu,\"out_hz\":%u,"
            "\"drop_oldest\":%llu,\"skip_empty\":%llu,\"reuse_hold\":%llu,"
            "\"pair_exact\":%llu,\"pair_noslot\":%llu,\"pair_dup\":%llu,\"pair_ambig\":%llu,"
            "\"pair_exact_pct\":%u,\"copy_wait_p50_us\":%u,\"copy_wait_p95_us\":%u,"
            "\"tag_ok\":%llu,\"tag_fail\":%llu,\"xefg_frames_presented\":%llu,\"xefg_result\":%d,"
            "\"gpu_busy_p50_us\":%u,\"gpu_period_p50_us\":%u,"
            "\"capability_lo_hz\":%u,\"capability_hi_hz\":%u,"
            "\"credit_stall\":%llu,\"credit_waits\":%llu,\"credit_inflight\":%u,"
            "\"credit_wait_us\":%u,\"events\":%u}\n",
            static_cast<unsigned long long>(session), static_cast<unsigned long long>(t_ms),
            static_cast<unsigned long long>(c.frames_in),
            static_cast<unsigned long long>(c.frames_pub),
            static_cast<unsigned long long>(c.frames_cons),
            static_cast<unsigned long long>(c.frames_present),
            static_cast<unsigned long long>(c.drops),
            static_cast<unsigned long long>(c.overrun),
            static_cast<unsigned long long>(c.no_slot),
            c.pace_state, c.k, c.refresh_hz,
            c.sess_phase, c.sess_settling, c.sess_engage,
            static_cast<unsigned long long>(c.acc_p50_us),
            static_cast<unsigned long long>(c.acc_p90_us),
            static_cast<unsigned long long>(c.tick_us), c.out_hz,
            static_cast<unsigned long long>(c.drop_oldest),
            static_cast<unsigned long long>(c.skip_empty),
            static_cast<unsigned long long>(c.reuse_hold),
            static_cast<unsigned long long>(c.pair_exact),
            static_cast<unsigned long long>(c.pair_noslot),
            static_cast<unsigned long long>(c.pair_dup),
            static_cast<unsigned long long>(c.pair_ambig),
            c.pair_exact_pct,
            copy_wait.pct(0.50), copy_wait.pct(0.95),
            static_cast<unsigned long long>(c.tag_ok),
            static_cast<unsigned long long>(c.tag_fail),
            static_cast<unsigned long long>(c.xefg_frames_presented), c.xefg_result,
            gpu_busy_p50_us, gpu_period_p50_us, cap_lo_hz, cap_hi_hz,
            static_cast<unsigned long long>(c.credit_stall),
            static_cast<unsigned long long>(c.credit_waits),
            c.credit_inflight, c.credit_wait_us,
            events.size());
        return std::string(b);
    }
};

}  // namespace mgpu::fg
