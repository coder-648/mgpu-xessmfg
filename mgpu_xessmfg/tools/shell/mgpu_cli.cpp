// ============================================================================
//  mgpu_xessmfg / tools / shell / mgpu_cli.cpp
//
//  **外壳 CLI（P6-4 先落 CLI，绘制后置）**：只做“规划/回显”，不执行安装、
//  不启动游戏。子命令：
//    ini                       打印 ini 模板（ini_map.h 单一来源）
//    ini Key=Value ...         校验并回显生效值
//    deploy install <dir> [--backup d] [--game-running] [--manifest v;f;path:hash:size...]
//    deploy restore <dir> [--backup d] [--game-running]
//    launch <exe> [--arg=a ...] [--cwd=...] [--env=K=V ...]  打印命令行
//    quirks <exe> [off|log|apply]                            逐项回显
//  Windows 侧由 scripts/deploy_*.ps1 执行真正的文件操作。
// ============================================================================
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "mgpu/shell/ini_map.h"
#include "mgpu/shell/deploy_plan.h"
#include "mgpu/shell/launch_plan.h"
#include "mgpu/shell/input_quirks.h"
#include "mgpu/shell/overlay_input.h"

using namespace mgpu::fg;

namespace {

const char* kind_name(DeployKind k) {
    switch (k) {
    case DeployKind::Backup:       return "backup ";
    case DeployKind::Copy:         return "copy   ";
    case DeployKind::WriteIni:     return "ini    ";
    case DeployKind::WriteManifest:return "manifest";
    case DeployKind::Remove:       return "remove ";
    case DeployKind::Restore:      return "restore";
    }
    return "?";
}

void print_plan(const DeployPlan& p) {
    std::printf("plan: ok=%d actions=%zu\n", p.ok ? 1 : 0, p.actions.size());
    if (!p.ok) { std::printf("error: %s\n", p.error.c_str()); return; }
    for (const auto& a : p.actions) {
        std::printf("  %s %s -> %s\n", kind_name(a.kind),
                    a.from.empty() ? "-" : a.from.c_str(),
                    a.to.empty() ? "-" : a.to.c_str());
    }
}

int cmd_ini(int argc, char** argv) {
    if (argc == 0) {
        std::fputs(ini_template().c_str(), stdout);
        return 0;
    }
    int bad = 0;
    for (int i = 0; i < argc; ++i) {
        const char* eq = std::strchr(argv[i], '=');
        if (eq == nullptr) { std::printf("skip (no '='): %s\n", argv[i]); ++bad; continue; }
        const std::string name(argv[i], eq - argv[i]);
        const std::string value(eq + 1);
        const IniKey* k = ini_find(name.c_str());
        if (k == nullptr) { std::printf("unknown key: %s\n", name.c_str()); ++bad; continue; }
        std::string err;
        if (!ini_validate(*k, value.c_str(), &err)) {
            std::printf("reject: %s\n", err.c_str());
            ++bad;
            continue;
        }
        std::printf("%s\n", ini_echo_line(*k, value.c_str()).c_str());
    }
    return bad == 0 ? 0 : 1;
}

int cmd_deploy(int argc, char** argv) {
    if (argc < 3) { std::printf("usage: deploy install|restore <dir> ...\n"); return 2; }
    const std::string sub(argv[1]);
    const std::string dir(argv[2]);
    std::string backup = dir + "/backup";
    bool game_running = false;
    for (int i = 3; i < argc; ++i) {
        if (std::strcmp(argv[i], "--game-running") == 0) { game_running = true; }
        else if (std::strncmp(argv[i], "--backup=", 9) == 0) { backup = argv[i] + 9; }
    }
    // 演示用文件清单（真实清单来自部署包 manifest）
    std::vector<FileEntry> files = {
        FileEntry{ "fakerFG.dll", fnv1a64_str("fakerFG.dll"), 1ull },
        FileEntry{ "xess_mfg_producer.dll", fnv1a64_str("xess_mfg_producer.dll"), 1ull },
        FileEntry{ "mgpu_consumer.exe", fnv1a64_str("mgpu_consumer.exe"), 1ull },
    };
    const DeployPlan p = (sub == "install")
        ? plan_install(files, dir, backup, "mgpu.ini", game_running)
        : plan_restore(files, dir, backup, "mgpu.ini", game_running);
    print_plan(p);
    return p.ok ? 0 : 1;
}

int cmd_launch(int argc, char** argv) {
    if (argc < 2) { std::printf("usage: launch <exe> [--arg=..] [--cwd=..] [--env=K=V]\n"); return 2; }
    LaunchPlan plan{};
    std::vector<std::string> args, env;
    std::string cwd;
    for (int i = 2; i < argc; ++i) {
        if (std::strncmp(argv[i], "--arg=", 6) == 0) { args.push_back(argv[i] + 6); }
        else if (std::strncmp(argv[i], "--cwd=", 6) == 0) { cwd = argv[i] + 6; }
        else if (std::strncmp(argv[i], "--env=", 6) == 0) { env.push_back(argv[i] + 6); }
        else { args.push_back(argv[i]); }
    }
    std::string err;
    if (!build_launch_plan(argv[1], args, cwd, env, &plan, &err)) {
        std::printf("error: %s\n", err.c_str());
        return 1;
    }
    std::printf("%s\n", command_line(plan).c_str());
    return 0;
}

int cmd_quirks(int argc, char** argv) {
    if (argc < 2) { std::printf("usage: quirks <exe> [off|log|apply]\n"); return 2; }
    const QuirksMode mode = (argc >= 3) ? quirks_mode_from_string(argv[2]) : QuirksMode::Log;
    std::vector<std::string> echo;
    const EffectiveQuirks q = resolve_quirks(argv[1], mode, &echo);
    for (const auto& line : echo) { std::printf("%s\n", line.c_str()); }
    std::printf("effective: known=%d depth_inverted=%d mv_invert_x=%d mv_invert_y=%d\n",
                q.known ? 1 : 0, q.depth_inverted ? 1 : 0, q.mv_invert_x ? 1 : 0,
                q.mv_invert_y ? 1 : 0);
    return 0;
}

// 块 24：叠加窗口/OSD/输入穿透的**规划回显**（不创建窗口）。
//   overlay                      默认 passthrough
//   overlay relay|layered|hidden 叠加开关
//   overlay osd <x> <y> <dpi> [bottom]  OSD 锚点（游戏客户区原点）
int cmd_overlay(int argc, char** argv) {
    OverlayPlanInput pi;
    int argi = 0;
    for (; argi < argc; ++argi) {
        const std::string a(argv[argi]);
        if (a == "relay") { pi.relay_input = true; }
        else if (a == "layered") { pi.layered = true; }
        else if (a == "hidden") { pi.hidden = true; }
        else if (a == "osd") { ++argi; break; }
        else { std::printf("unknown overlay flag: %s\n", a.c_str()); return 2; }
    }
    const OverlayPlan p = plan_overlay(pi);
    std::printf("overlay: mode=%s ex=0x%08X style=0x%08X click_through=%d show=%d"
                " layered_alpha=%d\n",
                p.mode == OverlayMode::Relay ? "relay"
                    : (p.mode == OverlayMode::Hidden ? "hidden" : "passthrough"),
                p.ex_style, p.style, p.click_through ? 1 : 0, p.show_window ? 1 : 0,
                p.apply_layered_alpha ? 1 : 0);
    // 维护拍：样式丢了/在背后/游戏窗口没了/焦点是否要回送
    OverlayMaintInput mi;
    mi.style_ok = false;
    mi.z_order_ok = false;
    mi.foreground_is_ours = true;
    mi.hidden = pi.hidden;
    const OverlayMaintOutput mo = plan_overlay_maint(mi);
    std::printf("maint: run=%d fix_style=%d fix_z=%d focus=%d exit=%d\n",
                mo.run ? 1 : 0, mo.fix_style ? 1 : 0, mo.fix_z_order ? 1 : 0,
                mo.return_focus ? 1 : 0, mo.exit_game_gone ? 1 : 0);
    if (argi > 0 && std::strcmp(argv[argi - 1], "osd") == 0) {
        if (argi + 2 >= argc) { std::printf("usage: overlay osd <x> <y> <dpi> [bottom]\n"); return 2; }
        OsdAnchorInput ai;
        ai.game_known = true;
        ai.game_x = std::atoi(argv[argi]);
        ai.game_y = std::atoi(argv[argi + 1]);
        ai.dpi = std::atoi(argv[argi + 2]);
        ai.corner = (argi + 3 < argc && std::strcmp(argv[argi + 3], "bottom") == 0)
                        ? OsdCorner::BottomLeft : OsdCorner::TopLeft;
        ai.game_h = 2160;
        ai.osd_h = 24;
        const OsdAnchor an = osd_anchor(ai);
        std::printf("osd: x=%d y=%d (corner=%s)\n", an.x, an.y,
                    ai.corner == OsdCorner::BottomLeft ? "bottom-left" : "top-left");
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("mgpu_cli: ini | deploy | launch | quirks | overlay\n");
        return 2;
    }
    const std::string cmd(argv[1]);
    if (cmd == "ini") { return cmd_ini(argc - 2, argv + 2); }
    if (cmd == "deploy") { return cmd_deploy(argc - 1, argv + 1); }
    if (cmd == "launch") { return cmd_launch(argc - 1, argv + 1); }
    if (cmd == "quirks") { return cmd_quirks(argc - 1, argv + 1); }
    if (cmd == "overlay") { return cmd_overlay(argc - 2, argv + 2); }
    std::printf("unknown command: %s\n", cmd.c_str());
    return 2;
}
