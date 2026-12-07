// ============================================================================
//  mgpu_xessmfg / tests / test_telemetry.cpp
//  遥测层：计数器/直方图/事件环(环绕)/JSONL schema。
// ============================================================================
#include <cstdio>
#include <cstring>
#include <string>
#include "mgpu/metrics/telemetry.h"

using namespace mgpu::fg;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

int main() {
    // 事件环环绕：推 300 条，容量 256，最旧应为 44，最新 299。
    {
        EventRing r;
        for (uint32_t i = 0; i < 300; ++i) { r.push(i, i, EvLevel::Info); }
        CHECK(r.size() == EventRing::kCap);
        Ev e{};
        CHECK(r.at(0, e)); CHECK(e.code == 44u);
        CHECK(r.at(255, e)); CHECK(e.code == 299u);
        Ev bad{};
        CHECK(!r.at(256, bad));
    }

    // 直方图：p50 在合理范围。
    {
        mgpu::DfLinkHist h{};
        for (int i = 1; i <= 100; ++i) { h.add(static_cast<uint64_t>(i)); }
        CHECK(h.count == 100u);
        const uint32_t p50 = h.pct(0.50);
        CHECK(p50 >= 1u && p50 <= 128u);
        CHECK(h.pct(0.95) >= p50);
    }

    // 聚合 + JSONL：键存在、数值正确。
    {
        Telemetry t{};
        t.c.frames_in = 123; t.c.frames_present = 250; t.c.tag_ok = 99; t.c.tag_fail = 1;
        t.c.xefg_frames_presented = 240; t.c.xefg_result = 0;
        t.c.pace_state = 0; t.c.k = 2; t.c.refresh_hz = 120; t.c.tick_us = 16667;
        t.c.pair_exact = 90; t.c.pair_noslot = 10; t.c.pair_exact_pct = 90;
        t.copy_wait.add(500); t.copy_wait.add(1500);
        t.events.push(1000, kEvXellInit, EvLevel::Info);
        const std::string line = t.to_json_line(0xABCDull, 1234ull);
        CHECK(line.find("\"frames_in\":123") != std::string::npos);
        CHECK(line.find("\"frames_present\":250") != std::string::npos);
        CHECK(line.find("\"tag_ok\":99") != std::string::npos);
        CHECK(line.find("\"xefg_frames_presented\":240") != std::string::npos);
        CHECK(line.find("\"pace_state\":0") != std::string::npos);
        CHECK(line.find("\"k\":2") != std::string::npos);
        CHECK(line.find("\"refresh_hz\":120") != std::string::npos);
        CHECK(line.find("\"tick_us\":16667") != std::string::npos);
        // pair_exact_pct 必须来自计数器（旧实现用 pair_latency 算出 0）。
        CHECK(line.find("\"pair_exact_pct\":90") != std::string::npos);
        CHECK(line.find("\"events\":1") != std::string::npos);
        CHECK(line.find("\"session\":43981") != std::string::npos);   // 0xABCD
        CHECK(line.back() == '\n');
    }

    std::printf("test_telemetry: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
