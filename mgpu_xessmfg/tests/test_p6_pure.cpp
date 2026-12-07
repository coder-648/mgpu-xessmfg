// ============================================================================
//  mgpu_xessmfg / tests / test_p6_pure.cpp
//
//  P6 纯逻辑：ini_map（P6-1）/ deploy_plan（P6-2/P6-5）/ launch_plan（P6-3）。
// ============================================================================
#include <cstdint>
#include <cstdio>
#include <string>

#include "mgpu/shell/deploy_plan.h"
#include "mgpu/shell/ini_map.h"
#include "mgpu/shell/launch_plan.h"

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) { ++g_pass; } else { ++g_fail; \
    std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } } while (0)
// 既可比较整数，也可比较 std::string（不做强转）
#define CHECK_EQ(a, b) do { if ((a) == (b)) { ++g_pass; } else { \
    std::printf("FAIL %s:%d  %s != %s\n", __FILE__, __LINE__, #a, #b); ++g_fail; } } while (0)

namespace {
using namespace mgpu::fg;

void test_ini_map() {
    CHECK(ini_find("TransportSlots") != nullptr);
    CHECK(ini_find("transportslots") != nullptr);      // 大小写不敏感
    CHECK(ini_find("nope") == nullptr);

    std::string err;
    CHECK(ini_validate(*ini_find("TransportSlots"), "16", &err));
    CHECK(!ini_validate(*ini_find("TransportSlots"), "0", &err));    // 越界
    CHECK(!ini_validate(*ini_find("TransportSlots"), "abc", &err));
    CHECK(ini_validate(*ini_find("UiPatch"), "off", &err));
    CHECK(!ini_validate(*ini_find("UiPatch"), "2", &err));
    CHECK(ini_validate(*ini_find("UiSource"), "Hudless", &err));
    CHECK(!ini_validate(*ini_find("UiSource"), "HudLess2", &err));

    // 安全默认（P7-3）：OSD/Dump 关、DumpFrames=0、Quirks=log、codec 关
    CHECK_EQ(std::string(ini_find("OSD")->def), std::string("0"));
    CHECK_EQ(std::string(ini_find("Dump")->def), std::string("0"));
    CHECK_EQ(std::string(ini_find("DumpFrames")->def), std::string("0"));
    CHECK_EQ(std::string(ini_find("Quirks")->def), std::string("log"));
    CHECK_EQ(std::string(ini_find("MvCodec")->def), std::string("0"));
    CHECK_EQ(std::string(ini_find("DepthCodec")->def), std::string("0"));
    CHECK_EQ(std::string(ini_find("TransportSlots")->def), std::string("16"));

    const std::string tpl = ini_template();
    CHECK(tpl.find("TransportSlots=16") != std::string::npos);
    CHECK(tpl.find("Quirks=log") != std::string::npos);
    for (uint32_t i = 0; i < kIniKeyCount; ++i) {
        const std::string needle = std::string(kIniKeys[i].name) + "=";
        CHECK(tpl.find(needle) != std::string::npos);
    }
    CHECK(ini_echo_line(*ini_find("TransportSlots"), "8").find("=8 (default 16)") !=
          std::string::npos);
}

void test_deploy_plan() {
    std::vector<FileEntry> files = {
        FileEntry{ "fakerFG.dll", 0x11u, 10u },
        FileEntry{ "xess_mfg_producer.dll", 0x22u, 20u },
    };
    std::string err;

    DeployPlan p = plan_install(files, "C:/game", "C:/game/backup", "mgpu.ini", false);
    CHECK(p.ok);
    CHECK_EQ(p.actions.size(), 6u);    // 2*(backup+copy) + ini + manifest
    CHECK(p.actions[0].kind == DeployKind::Backup);
    CHECK(p.actions[1].kind == DeployKind::Copy);
    CHECK_EQ(p.actions[0].to, std::string("C:/game/backup/fakerFG.dll"));
    CHECK_EQ(p.actions[1].to, std::string("C:/game/fakerFG.dll"));
    CHECK(p.actions[4].kind == DeployKind::WriteIni);
    CHECK(p.actions[5].kind == DeployKind::WriteManifest);

    DeployPlan bad = plan_install(files, "C:/game", "C:/game/backup", "mgpu.ini", true);
    CHECK(!bad.ok);
    CHECK(bad.error.find("running") != std::string::npos);

    DeployPlan r = plan_restore(files, "C:/game", "C:/game/backup", "mgpu.ini", false);
    CHECK(r.ok);
    CHECK(r.actions.front().kind == DeployKind::Remove);
    CHECK_EQ(r.actions.front().to, std::string("C:/game/mgpu.ini"));
    CHECK(r.actions[1].kind == DeployKind::Restore);
    CHECK_EQ(r.actions[1].from, std::string("C:/game/backup/xess_mfg_producer.dll"));
    CHECK(r.actions.back().kind == DeployKind::Remove);

    Manifest want{ "1.2.3", "trackb/xm1", files };
    Manifest have = want;
    CHECK(manifest_matches(want, have, &err));
    Manifest newer = want; newer.version = "1.2.4";
    CHECK(!manifest_matches(want, newer, &err));
    CHECK(err.find("version") != std::string::npos);
    Manifest flavor = want; flavor.flavor = "tracka";
    CHECK(!manifest_matches(want, flavor, &err));
    Manifest missing = want; missing.files.pop_back();
    CHECK(!manifest_matches(want, missing, &err));
    CHECK(err.find("missing") != std::string::npos);
    Manifest hash = want; hash.files[0].hash = 0xFFFFu;
    CHECK(!manifest_matches(want, hash, &err));

    const std::string txt = manifest_text(want);
    CHECK(txt.find("version=1.2.3") != std::string::npos);
    CHECK(txt.find("flavor=trackb/xm1") != std::string::npos);
    CHECK(txt.find("fakerFG.dll") != std::string::npos);
}

void test_launch_plan() {
    CHECK_EQ(quote_arg("plain"), std::string("plain"));
    CHECK_EQ(quote_arg(""), std::string("\"\""));
    CHECK_EQ(quote_arg("a b"), std::string("\"a b\""));
    CHECK_EQ(quote_arg("a\\\"b"), std::string("\"a\\\\\\\"b\""));   // 引号前反斜杠翻倍
    CHECK_EQ(quote_arg("C:\\dir with space\\"), std::string("\"C:\\dir with space\\\\\""));

    LaunchPlan p{};
    std::string err;
    CHECK(build_launch_plan("C:\\game\\Cyberpunk2077.exe",
                            { "-windowed", "--userdir=C:\\Users\\a b" },
                            "C:\\game", { "MGPU_PACE=1" }, &p, &err));
    CHECK(p.redirect_stdout);
    const std::string cl = command_line(p);
    CHECK(cl.find("\"-windowed\"") == std::string::npos);            // 无空格不引号
    CHECK(cl.find("\"--userdir=C:\\Users\\a b\"") != std::string::npos);
    CHECK(cl.rfind("C:\\game\\Cyberpunk2077.exe", 0) == 0);

    CHECK(!build_launch_plan("", {}, "", {}, &p, &err));
    CHECK(!build_launch_plan("x.exe", {}, "", { "BAD" }, &p, &err));
    CHECK(!build_launch_plan("x.exe", {}, "", { "=v" }, &p, &err));
}

}  // namespace

int main() {
    test_ini_map();
    test_deploy_plan();
    test_launch_plan();
    std::printf("test_p6_pure: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
