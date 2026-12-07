// ============================================================================
//  mgpu_xessmfg / tests / test_p7_pure.cpp
//
//  P7 纯逻辑（P7-2）：输入 quirks 的三种模式与“未知 exe 不修正”。
//  诊断包脚本 / OSD 默认关 / 删除第二控制器属于脚本与构建事实，见 22 与 07。
// ============================================================================
#include <cstdio>
#include <string>
#include <vector>

#include "mgpu/shell/input_quirks.h"

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } } while (0)
#define CHECK_EQ(a, b) do { auto _a = (a); auto _b = (b); if (_a == _b) { ++g_pass; } else { \
    std::printf("FAIL %s:%d  %s(%lld) != %s(%lld)\n", __FILE__, __LINE__, \
    #a, (long long)_a, #b, (long long)_b); ++g_fail; } } while (0)

namespace {
using namespace mgpu::fg;

void test_quirks_modes() {
    // off：不查、不回显、不修正
    std::vector<std::string> echo;
    EffectiveQuirks q = resolve_quirks("Cyberpunk2077.exe", QuirksMode::Off, &echo);
    CHECK(!q.known);
    CHECK(echo.empty());

    // log（默认）：命中 profile、逐项回显，但**不改变行为**
    echo.clear();
    q = resolve_quirks("Cyberpunk2077.exe", QuirksMode::Log, &echo);
    CHECK(q.known);
    CHECK(!q.depth_inverted);          // log 模式不改
    CHECK_EQ(q.mv_scale_x, 1.0f);
    CHECK_EQ(echo.size(), 2u);
    CHECK(echo[0].find("mode=log") != std::string::npos);
    CHECK(echo[1].find("depth_inverted=1") != std::string::npos);

    // apply：应用 profile
    echo.clear();
    q = resolve_quirks("cyberpunk2077.EXE", QuirksMode::Apply, &echo);   // 大小写不敏感
    CHECK(q.known);
    CHECK(q.depth_inverted);
    CHECK(!q.mv_invert_x);
    CHECK_EQ(q.mv_scale_y, 1.0f);

    // 未知 exe：无论哪种模式都不修正
    for (QuirksMode m : { QuirksMode::Log, QuirksMode::Apply }) {
        echo.clear();
        const EffectiveQuirks u = resolve_quirks("UnknownGame.exe", m, &echo);
        CHECK(!u.known);
        CHECK(!u.depth_inverted);
        CHECK(!u.mv_invert_x);
        CHECK_EQ(u.mv_scale_x, 1.0f);
        CHECK(!echo.empty());
        CHECK(echo[0].find("profile=unknown") != std::string::npos);
    }
    // nullptr exe 安全
    CHECK(!resolve_quirks(nullptr, QuirksMode::Log, nullptr).known);
}

void test_quirks_mode_parse() {
    CHECK(quirks_mode_from_string("off") == QuirksMode::Off);
    CHECK(quirks_mode_from_string("apply") == QuirksMode::Apply);
    CHECK(quirks_mode_from_string("log") == QuirksMode::Log);
    CHECK(quirks_mode_from_string("anything") == QuirksMode::Log);   // 默认 log（I10）
}

}  // namespace

int main() {
    test_quirks_modes();
    test_quirks_mode_parse();
    std::printf("test_p7_pure: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
