// ============================================================================
//  tests/test_pf_slot.cpp — 深度 1 交接（prep_slot.h）纯核单测
//
//  验证 docs/rewrite/35_PROBE_POLICY_AND_PRESENTER §3.3/§3.4/§4.1：
//   ① 三态机：Free → Filled → Consuming → Free，槽内容原样搬运
//   ② 深度 1：槽未 release 时生产侧**阻塞**（不覆盖在用的槽）
//   ③ 呈现侧等到 Filled 才返回（无帧时不返回垃圾）
//   ④ release 后生产侧被唤醒，且**只有**那一批能进去
//   ⑤ quit：close() 唤醒阻塞中的生产侧并返回 false
//   ⑥ quit：close() 前已填的槽**不丢**（呈现侧仍能取走），之后 take 返回 false
//   ⑦ release/fill/take 在 Closing 后幂等不崩（退出路径会被重复调）
//   ⑧ 计数与 held() 反映真实占用
//  纯核，Linux 直接跑。
// ============================================================================
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <thread>

#include "mgpu/runtime/prep_slot.h"

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

namespace {

using mgpu::runtime::Depth1Handoff;

// 与 host 侧 §3.3 PrepSlot 同形（这里只留可比较的标量 + 一个"指针"）。
struct Slot {
    uint32_t mv_slot = 0;
    uint64_t mv_seq  = 0;
    uint32_t fg_pid  = 0;
    uint64_t prep_val = 0;
    void*    sink    = nullptr;
    uint32_t up_idx  = 0;
    bool     hud_ok  = false;
    bool     mv_ok   = true;
};

void test_basic_cycle() {
    Depth1Handoff<Slot> q;
    CHECK(q.state() == Depth1Handoff<Slot>::State::Free);
    CHECK(!q.held());

    Slot a{};
    a.mv_slot = 3; a.mv_seq = 77; a.fg_pid = 11; a.prep_val = 9;
    a.sink = reinterpret_cast<void*>(0x1234); a.up_idx = 1; a.hud_ok = true;
    CHECK(q.fill(a));
    CHECK(q.state() == Depth1Handoff<Slot>::State::Filled);
    CHECK(q.held());
    CHECK(q.filled() == 1u);
    CHECK(q.taken() == 0u);

    Slot b{};
    CHECK(q.take(b));
    CHECK(b.mv_slot == 3u && b.mv_seq == 77u && b.fg_pid == 11u && b.prep_val == 9u);
    CHECK(b.sink == a.sink && b.up_idx == 1u && b.hud_ok);
    CHECK(q.state() == Depth1Handoff<Slot>::State::Consuming);
    CHECK(q.taken() == 1u);

    q.release();
    CHECK(q.state() == Depth1Handoff<Slot>::State::Free);
    CHECK(!q.held());
    // 下一批可以立刻进
    CHECK(q.fill(a));
    q.release();
}

// ② 深度 1：槽在 Consuming/Filled 时，生产侧必须阻塞。
void test_depth1_blocks_producer() {
    Depth1Handoff<Slot> q;
    Slot a{}; a.mv_seq = 1;
    Slot b{}; b.mv_seq = 2;

    CHECK(q.fill(a));
    std::atomic<int> second_ok{-1};
    std::thread producer([&] {
        // 槽还是 Filled（呈现侧没取走）→ 这里必须等到 release 之后才返回
        second_ok.store(q.fill(b) ? 1 : 0);
    });

    // 先确认它确实被挡住了（给足时间；若立刻返回就是深度 >1 或漏锁）
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    CHECK(second_ok.load() == -1);
    CHECK(q.state() == Depth1Handoff<Slot>::State::Filled);

    Slot got{};
    CHECK(q.take(got));
    CHECK(got.mv_seq == 1u);            // 先到的那批，不被覆盖
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(second_ok.load() == -1);      // 还在 Consuming，依然挡住

    q.release();
    producer.join();
    CHECK(second_ok.load() == 1);       // release 之后才进去
    CHECK(q.take(got));
    CHECK(got.mv_seq == 2u);
    q.release();
    CHECK(q.filled() == 2u && q.taken() == 2u);
}

// ③ 呈现侧等到 Filled 才返回。
void test_consumer_waits_for_fill() {
    Depth1Handoff<Slot> q;
    Slot a{}; a.mv_seq = 42;
    std::atomic<int> got_seq{-1};
    std::thread consumer([&] {
        Slot s{};
        if (q.take(s)) { got_seq.store(static_cast<int>(s.mv_seq)); }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    CHECK(got_seq.load() == -1);
    CHECK(q.fill(a));
    consumer.join();
    CHECK(got_seq.load() == 42);
    q.release();
}

// ⑤ quit：close() 唤醒阻塞中的生产侧 → fill 返回 false。
void test_close_wakes_blocked_producer() {
    Depth1Handoff<Slot> q;
    Slot a{}; a.mv_seq = 7;
    CHECK(q.fill(a));                       // 槽被占住 → 生产侧下一步会阻塞

    std::atomic<int> r{-1};
    std::thread producer([&] {
        Slot b{}; b.mv_seq = 8;
        r.store(q.fill(b) ? 1 : 0);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    CHECK(r.load() == -1);
    q.close();
    producer.join();
    CHECK(r.load() == 0);                   // quit 把它唤醒了，且没落槽
    CHECK(q.closing());
}

// ⑥ quit：close() 之前填好的槽不丢 —— 呈现侧仍能取走，之后 take 返回 false。
void test_close_does_not_drop_filled_slot() {
    Depth1Handoff<Slot> q;
    Slot a{}; a.mv_seq = 99;
    CHECK(q.fill(a));
    q.close();
    CHECK(q.held());                        // 槽还在

    Slot got{};
    CHECK(q.take(got));                     // Closing 但 Filled → 照样取得到
    CHECK(got.mv_seq == 99u);
    q.release();
    CHECK(!q.held());
    Slot none{};
    CHECK(!q.take(none));                   // 之后就没有了
}

// ⑦ 退出路径的幂等性（host 的 quit 会重复调 release/close）。
void test_closing_idempotent() {
    Depth1Handoff<Slot> q;
    q.close();
    q.close();
    Slot a{};
    CHECK(!q.fill(a));
    CHECK(!q.take(a));
    q.release();
    q.release();
    CHECK(q.closing());
    CHECK(!q.held());
    CHECK(q.filled() == 0u && q.taken() == 0u);
}

// 多轮往返：状态机不会漏状态（每轮 Filled→Consuming→Free）。
void test_many_round_trips() {
    Depth1Handoff<Slot> q;
    uint64_t last = 0;
    for (uint32_t i = 0; i < 500u; ++i) {
        Slot s{}; s.mv_seq = i;
        CHECK(q.fill(s));
        Slot got{};
        CHECK(q.take(got));
        CHECK(got.mv_seq == static_cast<uint64_t>(i));
        CHECK(got.mv_seq > last || i == 0u);
        last = got.mv_seq;
        q.release();
        CHECK(q.state() == Depth1Handoff<Slot>::State::Free);
    }
    CHECK(q.filled() == 500u && q.taken() == 500u);
}

}  // namespace

int main() {
    test_basic_cycle();
    test_depth1_blocks_producer();
    test_consumer_waits_for_fill();
    test_close_wakes_blocked_producer();
    test_close_does_not_drop_filled_slot();
    test_closing_idempotent();
    test_many_round_trips();

    std::printf("test_pf_slot: %d passed, %d failed\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
