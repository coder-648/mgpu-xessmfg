// ============================================================================
//  mgpu_xessmfg / tests / test_p5_pure.cpp
//
//  P5 纯逻辑：
//    · P5-5 `OutputStats`（spacing p50/p95、q_meas、CV、k_switches/run_max）；
//    · P5-1/P5-2 `Telemetry` 新 schema 字段与事件行导出（崩溃安全 flush）。
// ============================================================================
#include <cstdio>
#include <cstring>
#include <vector>

#include "mgpu/metrics/output_stats.h"
#include "mgpu/metrics/telemetry.h"

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } } while (0)
#define CHECK_EQ(a, b) do { auto _a = (a); auto _b = (b); if (_a == _b) { ++g_pass; } else { \
    std::printf("FAIL %s:%d  %s(%lld) != %s(%lld)\n", __FILE__, __LINE__, \
    #a, (long long)_a, #b, (long long)_b); ++g_fail; } } while (0)

namespace {
using namespace mgpu::fg;

void test_output_stats_steady() {
    OutputStats o;
    uint64_t t = 1000u;
    for (int i = 0; i < 32; ++i) {
        o.add(t, 2u);
        t += 16667u;                     // 60Hz 下 k=2 的批周期
    }
    CHECK_EQ(o.total(), 32u);
    CHECK_EQ(o.samples(), 31u);
    CHECK_EQ(o.spacing_p50_us(), 16667ull);
    CHECK_EQ(o.spacing_p95_us(), 16667ull);
    CHECK(o.cv() < 1e-9);
    CHECK_EQ(o.k_switches(), 0u);
    CHECK_EQ(o.run_max(), 32u);
    const double q = o.q_meas_ms();
    CHECK(q > 16.6 && q < 16.7);
}

void test_output_stats_shift() {
    OutputStats o;
    uint64_t t = 1000u;
    for (int i = 0; i < 10; ++i) { o.add(t, 2u); t += 16667u; }
    for (int i = 0; i < 10; ++i) { o.add(t, 3u); t += 11111u; }
    CHECK_EQ(o.k_switches(), 1u);
    CHECK_EQ(o.run_max(), 10u);
    CHECK(o.spacing_p50_us() == 16667ull || o.spacing_p50_us() == 11111ull);
    CHECK(o.cv() > 0.0);
}

void test_telemetry_schema_and_events() {
    Telemetry tel{};
    tel.c.acc_p50_us = 16667u;
    tel.c.acc_p90_us = 16700u;
    tel.c.tick_us = 16667u;
    tel.c.out_hz = 120u;
    tel.c.pair_exact = 900u;
    tel.c.pair_noslot = 5u;
    tel.c.drop_oldest = 2u;
    tel.events.push(1234u, kEvTagFail, EvLevel::Warn);
    tel.events.push(2345u, kEvSessionReset, EvLevel::Info);

    const std::string line = tel.to_json_line(0xABCull, 1000u);
    CHECK(line.find("\"acc_p90_us\":16700") != std::string::npos);
    CHECK(line.find("\"out_hz\":120") != std::string::npos);
    CHECK(line.find("\"pair_exact\":900") != std::string::npos);
    CHECK(line.find("\"drop_oldest\":2") != std::string::npos);
    CHECK(line.find("\"events\":2") != std::string::npos);
    CHECK(line.back() == '\n');

    // 事件行导出（P5-2）：一行一条、含 session/ev/level
    std::FILE* f = std::tmpfile();
    CHECK(f != nullptr);
    if (f != nullptr) {
        tel.events.write_lines(f, 0xABCull);
        std::fflush(f);
        std::rewind(f);
        char buf[4096]{};
        const size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
        const std::string s(buf, n);
        CHECK(s.find("\"session\":2748") != std::string::npos);   // 0xABC
        CHECK(s.find("\"ev\":4") != std::string::npos);           // kEvTagFail
        CHECK(s.find("\"level\":1") != std::string::npos);
        CHECK(s.find('\n') != std::string::npos);
        std::fclose(f);
    }
}

}  // namespace

int main() {
    test_output_stats_steady();
    test_output_stats_shift();
    test_telemetry_schema_and_events();
    std::printf("test_p5_pure: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
