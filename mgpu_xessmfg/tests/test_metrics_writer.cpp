// ============================================================================
//  mgpu_xessmfg / tests / test_metrics_writer.cpp
//  metrics 后台写线程：格式化、抽干到文件、后台线程写出（线程安全、不阻塞）。
// ============================================================================
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <string>
#include "mgpu/metrics/metric_sink.h"
#include "mgpu/metrics/writer.h"

using namespace mgpu::fg;
static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_EQ(a, b) do { auto _a = (a); auto _b = (b); if (_a == _b) { ++g_pass; } else { \
    ++g_fail; std::printf("FAIL %s:%d %s(%lld)!=%s(%lld)\n", __FILE__, __LINE__, \
    #a, (long long)_a, #b, (long long)_b); } } while (0)

static std::string read_all(std::FILE* f) {
    std::fflush(f);
    std::rewind(f);
    std::string s;
    char buf[1024];
    size_t r;
    while ((r = std::fread(buf, 1, sizeof(buf), f)) > 0) s.append(buf, r);
    return s;
}
static int count_lines(const std::string& s) {
    int n = 0; for (char c : s) if (c == '\n') ++n; return n;
}

// 生成 k 个窗口到 sink（每个窗口不同 pres 计数）。
static void make_windows(MetricSink& s, uint32_t k, uint64_t win_us = 1000) {
    s.tick(0);   // 起点
    for (uint32_t i = 1; i <= k; ++i) {
        s.live().frames_presented = i;
        s.live().drop_oldest      = i % 3u;
        s.tick(static_cast<uint64_t>(i) * win_us);
    }
}

int main() {
    // 1) 格式化
    {
        WindowCounters w;
        w.start_us = 1000; w.end_us = 2000;
        w.frames_captured = 30; w.frames_presented = 28;
        w.drop_oldest = 3; w.skip_empty = 1; w.reuse_hold = 2; w.drop_dup = 0;
        w.k_switches = 1; w.hitches = 4;
        const std::string line = format_window_json(w);
        CHECK(line.back() == '\n');
        CHECK(line.find("\"pres\":28") != std::string::npos);
        CHECK(line.find("\"drop_oldest\":3") != std::string::npos);
        CHECK(line.find("\"win_ms\":1.000") != std::string::npos);
    }

    // 2) 抽干到文件
    {
        MetricSink s(8, 1000);
        make_windows(s, 3);
        std::FILE* f = std::tmpfile();
        CHECK(f != nullptr);
        const uint32_t n = drain_windows_to_file(s, f);
        CHECK_EQ(n, 3u);
        CHECK_EQ(count_lines(read_all(f)), 3);
        std::fclose(f);
    }

    // 3) 后台线程写出
    {
        MetricSink s(8, 1000);
        make_windows(s, 5);
        std::FILE* f = std::tmpfile();
        CHECK(f != nullptr);
        MetricWriter wr(s, f, 5);
        wr.start();
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
        wr.stop();
        CHECK_EQ(count_lines(read_all(f)), 5);
        std::fclose(f);
    }

    std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
