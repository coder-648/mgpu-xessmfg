#!/usr/bin/env python3
# ============================================================================
#  E:\mgpu_trackb_test\bench\perf\run_scenarios_win.py
#
#  复现台「变输入 + 自动 k」场景矩阵(2026-12-15)：
#    在 4K / fr_direct 100% MV+Depth / UI sparse 下，用 fr_harness.exe 新的
#    变帧率脚本(HARNESS_HZ_SCRIPT)和渲染卡重负载(HARNESS_GPU_LOAD_COPIES)
#    模拟 CP2077 真机的原生帧率波动(~25/30/40/45/70fps)+ 重载，
#    跑自动档 k(MGPU_HOST_FG_K=0)与固定 k=4 对照，验证：
#      · 2077 真机观察到的 k 4<->3 振荡能否在复现台稳定复现；
#      · drainfail(k=4 时 1:1 取 WGC 颜色帧)能否复现；
#      · 修自动 k 之后，上述场景应保持 out≈min(k·in, 120)。
#
#  用法(Windows cmd)：
#     cd /d E:\mgpu_trackb_test
#     python bench\perf\run_scenarios_win.py --dry-run
#     python bench\perf\run_scenarios_win.py --duration 44 --only auto_steady_30,auto_fluc_30_40
# ============================================================================
import argparse
import csv
import os
import re
import shutil
import statistics
import subprocess
import sys
import time

ROOT = r"E:\mgpu_trackb_test"
PERF = os.path.join(ROOT, "bench", "perf")
PROD_BAT = os.path.join(PERF, "prod_base.bat")
CONS_BAT = os.path.join(PERF, "cons_base.bat")
VERIFY_GATE = os.path.join(PERF, "verify_fg_gate_harness.py")
VERIFY_EVENTS = os.path.join(PERF, "verify_fg_events.py")
GAME = r"E:\SteamLibrary\steamapps\common\Cyberpunk 2077\bin\x64"
LOGROOT = os.path.join(ROOT, "logs", "scenarios")
FRAMES = "1000000"
# ★ 2026-12-19：视觉判断数据集目录(默认最新 v17_raw：全 150 帧 + 真实相机/投影/jitter/frame.bin；
#   可用 MGPU_V16_DATA 覆盖做 A/B，例如 v16_raw 无元数据走兜底)
DS_V16_RAW = os.environ.get("MGPU_V16_DATA") or r"D:\mgpu_dataset\20261219_r10_v18_raw"

# 公共环境：与 2077 真机推荐配置对齐(fr_direct 100% + UI sparse + 无 marker)
BASE_ENV = {
    "MGPU_FR_CODEC": "1",
    "MGPU_MV_IMPL": "fr_direct",
    "MGPU_DP_IMPL": "fr_direct",
    "MGPU_UI_PROTO": "codec",
    "MGPU_UI_IMPL": "fr_direct",
    "MGPU_MV_SCALE_PCT": "100",
    "MGPU_DEPTH_FP16": "1",
    "MGPU_HARNESS_HUDLESS": "1",
    "MGPU_RESTART_ON_LAYOUT": "0",   # bench: layout change must not restart the consumer process
    "MGPU_MARKER": "0",
    "MGPU_MARKER_READ": "0",
    "MGPU_WGC_LAGMARK": "0",
    "MGPU_PF_THREAD": "0",
    "MGPU_COLOUR_DIRECT_SRV": "1",
    "MGPU_COLOUR_D11": "0",
    "MGPU_HUDLESS_LUT": "1",
    "MGPU_LUT_EVERY": "4",
    "MGPU_PF_DEPTH": "1",
    "MGPU_FSR_REGULATE": "1",
    "MGPU_HAS_LIMITER": "1",
    "MGPU_CREDIT": "1",
    # 模拟游戏 render 耗时：每帧把 work pad 到 0.9 × (1000/hz)(2077 真机 work≈帧周期)
    "HARNESS_WORK_FRAC": "0.9",
}

# ★ 2026-12-25（82）：FG 门控复现台场景族（gate_flap_*/menu_burst/loading_stall/
#   size_switch/consumer_kill）。公共 env 与 run_fg_epoch_auto.bat（76 已验证 PASS）对齐，
#   但以 BASE_ENV 为底覆盖：marker=1（供 pair2/real_at_present）、synthetic pattern+nodata、
#   OWN_ASYNC/STREAM_EXEC/waitable、FR_CODEC/fr_direct、固定 k=4、30fps 输入。
FG_GATE_ENV = {
    "MGPU_COLOUR_PROTO": "wgc",
    "MGPU_COLOUR_IMPL": "fr_direct",
    "MGPU_COLOUR_POST_PRESENT": "1",
    "MGPU_FR_CODEC": "1",
    "MGPU_MV_IMPL": "fr_direct",
    "MGPU_DP_IMPL": "fr_direct",
    "MGPU_UI_PROTO": "codec",
    "MGPU_UI_IMPL": "fr_direct",
    "MGPU_MV_SCALE_PCT": "100",
    "MGPU_DEPTH_FP16": "1",
    "MGPU_HARNESS_HUDLESS": "1",
    "MGPU_RESTART_ON_LAYOUT": "0",
    "MGPU_MARKER": "1",
    "MGPU_MARKER_READ": "1",
    "MGPU_WGC_LAGMARK": "0",
    "MGPU_PF_THREAD": "1",
    "MGPU_PF_DEPTH": "2",
    "MGPU_PF_RATCHET": "0",
    "MGPU_COLOUR_DIRECT_SRV": "1",
    "MGPU_COLOUR_D11": "0",
    "MGPU_HUDLESS_LUT": "1",
    "MGPU_LUT_EVERY": "4",
    "MGPU_FSR_REGULATE": "1",
    "MGPU_HAS_LIMITER": "0",
    "MGPU_CREDIT": "1",
    "HARNESS_WORK_FRAC": "0",
    "MGPU_OWN_ASYNC": "1",
    "MGPU_OWN_STREAM_EXEC": "1",
    "MGPU_HOST_WAITABLE": "1",
    "MGPU_OWN_WAITABLE": "1",
    "MGPU_OWN_MAXLAT": "4",
    "MGPU_OWN_PRESENT_SYNC": "1",
    "MGPU_OWN_PACE": "0",
    "MGPU_HOST_FG_K": "4",
    "MGPU_FR_CSO_DIR": r"E:\mgpu_trackb_test\bin\shaders",
    "MGPU_DUMP_1X_FRAMES": "0",
    "MGPU_HARNESS_NODATA": "1",
    "MGPU_HARNESS_PATTERN": "1",
    "HARNESS_HZ": "30",
    "HARNESS_FG_GATE_WARMUP_MS": "4000",
    "MGPU_FG_OFF_GRACE_MS": "1500",
    "MGPU_FG_STOP_GRACE_MS": "3000",
}
FG_GATE_TAGS = {
    "gate_flap_fast", "gate_flap_burst", "gate_flap_long", "menu_burst",
    "loading_stall", "size_switch", "consumer_kill",
}

# ★ 2026-12-25（84 §25.4）：事件总线（MGPU_FG_BUS=1）场景族 —— stream 颜色 + bus supervisor/worker。
BUS_ENV = dict(FG_GATE_ENV)
BUS_ENV.update({
    "MGPU_FG_BUS": "1",
    "MGPU_FG_EVIDENCE_TIMEOUT_MS": "0",      # bench: harness 不逐帧给证据（真机默认 450ms）
    "MGPU_COLOUR_PROTO": "stream",
    "MGPU_FG_OFF_GRACE_MS": "1500",
    "MGPU_FG_STANDBY_TEARDOWN_MS": "10000",
})
BUS_TAGS = {
    "ev_flap_coalesce", "ev_flap_burst", "ev_1x_standby", "ev_menu_burst",
    "ev_long_off_teardown", "ev_geometry", "ev_worker_kill",
    "ev_loading_stall", "ev_consumer_kill",
}
TAG_DURATION = {
    "gate_flap_fast": 16.0,
    "gate_flap_burst": 20.0,
    "gate_flap_long": 34.0,
    "menu_burst": 30.0,
    "loading_stall": 26.0,
    "size_switch": 26.0,
    "consumer_kill": 24.0,
    "ev_flap_coalesce": 14.0,
    "ev_1x_standby": 22.0,
    "ev_geometry": 26.0,
    "ev_worker_kill": 20.0,
    "ev_loading_stall": 22.0,
    "ev_consumer_kill": 16.0,
    "ev_flap_burst": 16.0,
    "ev_menu_burst": 22.0,
    "ev_long_off_teardown": 24.0,
}

# tag -> (scenario_env, 说明)
SCENARIOS = [
    ("auto_steady_30",
     {"MGPU_HOST_FG_K": "0", "HARNESS_HZ": "30"},
     "自动档 @ 30fps 稳态：期望 k=4 / out≈120；观察 1:1 取帧 drainfail"),
    ("auto_steady_40",
     {"MGPU_HOST_FG_K": "0", "HARNESS_HZ": "40"},
     "自动档 @ 40fps 稳态：期望 k=3(3×40=120)或 k=4 被限回 30"),
    ("auto_steady_60",
     {"MGPU_HOST_FG_K": "0", "HARNESS_HZ": "60"},
     "自动档 @ 60fps 稳态：期望 k=2 / out≈120"),
    # ★ 2026-12-20：探针回退场景 —— 38fps 时 k=4 回压中，探针 4->3 会让 out=114(<118) → 应回退 k=4 稳定
    ("auto_steady_38",
     {"MGPU_HOST_FG_K": "0", "HARNESS_HZ": "38"},
     "自动档 @ 38fps：k=4 回压中；探针降到 3 输出仅 ~114 → 应回退 4 并保持稳定"),
    ("auto_fluc_30_40",
     {"MGPU_HOST_FG_K": "0", "HARNESS_HZ_SCRIPT": "40:6000,30:4000"},
     "2077 模式：40fps<->30fps 循环(10s 周期)；复现自动 k 4<->3 振荡"),
    ("auto_fluc_heavy",
     {"MGPU_HOST_FG_K": "0",
      "HARNESS_HZ_SCRIPT": "45:2000,32:3000,26:2000,38:2000",
      "HARNESS_HZ_JITTER": "0.12",
      "HARNESS_GPU_LOAD_COPIES": "8"},
     "重负载：45/32/26/38fps + ±12% 抖动 + 每帧 8×4K CopyResource"),
    ("auto_light_burst",
     {"MGPU_HOST_FG_K": "0", "HARNESS_HZ_SCRIPT": "30:3000,70:1500"},
     "轻载突发：30fps 中插入 70fps 段(限帧器回压 -> mk gated)"),
    # ★ 2026-12-15：波动输入场景(own presenter 动态 k：2<->4 / 3<->4 实际切换)
    ("auto_fluc_30_60",
     {"MGPU_HOST_FG_K": "0", "HARNESS_HZ_SCRIPT": "60:3000,30:4000"},
     "波动 60<->30fps：自动 k 应 2<->4 动态切换(own presenter set_k)"),
    ("auto_fluc_30_40_jit",
     {"MGPU_HOST_FG_K": "0", "HARNESS_HZ_SCRIPT": "40:3000,30:4000",
      "HARNESS_HZ_JITTER": "0.15"},
     "波动 40<->30fps + ±15% 抖动(纯输入波动，无 GPU 负载)"),
    ("fixed4_fluc_30_40",
     {"MGPU_HOST_FG_K": "4", "HARNESS_HZ_SCRIPT": "40:3000,30:4000"},
     "对照：固定 k=4 + 同样 40/30fps 波动；期望 out≈120 且无换档"),
    ("fixed4_steady_30",
     {"MGPU_HOST_FG_K": "4", "HARNESS_HZ": "30"},
     "对照：固定 k=4 + 30fps 稳态(1:1 WGC 取帧)"),
    # ★ 2026-12-15 真机问题 A/B：模型 (keep2x vs ported) / UI-HUDless 浪费
    ("auto_steady_30_keep2x",
     {"MGPU_HOST_FG_K": "0", "HARNESS_HZ": "30", "MGPU_MFG_PORT": "0"},
     "A/B：keep2x(model 18) + UI patch；看 exec 开销 / 画质(关 ported model 15->16)"),
    ("auto_steady_30_noui",
     {"MGPU_HOST_FG_K": "0", "HARNESS_HZ": "30",
      "MGPU_UI_PATCH": "0", "MGPU_TAG_HUDLESS": "0", "MGPU_HARNESS_HUDLESS": "0"},
     "A/B：仍用 ported model，但关 UI/HUDless 流水线(own uiMode=NONE 时是纯浪费)"),
    ("auto_steady_30_keep2x_noui",
     {"MGPU_HOST_FG_K": "0", "HARNESS_HZ": "30", "MGPU_MFG_PORT": "0",
      "MGPU_UI_PATCH": "0", "MGPU_TAG_HUDLESS": "0", "MGPU_HARNESS_HUDLESS": "0"},
     "A/B：keep2x + 关 UI/HUDless"),
    # ★ 2026-12-15：marker 精准配对(排除时间戳启发式配对造成的伪影)
    ("auto_steady_30_marker",
     {"MGPU_HOST_FG_K": "0", "HARNESS_HZ": "30",
      "MGPU_MARKER": "1", "MGPU_MARKER_READ": "1", "MGPU_WGC_LAGMARK": "1"},
     "30fps 稳态 + marker 精准配对(prod marker=1 / cons read+lagmark=1)"),
    ("auto_fluc_30_40_marker",
     {"MGPU_HOST_FG_K": "0", "HARNESS_HZ_SCRIPT": "40:6000,30:4000",
      "MGPU_MARKER": "1", "MGPU_MARKER_READ": "1", "MGPU_WGC_LAGMARK": "1"},
     "40<->30fps 波动 + marker 精准配对"),
    # ★ 2026-12-16：配对/延迟(WGC lagmark 0/1 与输出缓冲)
    ("pair_lag0",
     {"MGPU_HOST_FG_K": "0", "HARNESS_HZ": "30",
      "MGPU_MARKER": "1", "MGPU_MARKER_READ": "1", "MGPU_WGC_LAGMARK": "0"},
     "配对/延迟 A/B：marker + WGC_LAGMARK=0(低延迟路径，检查 strict 配对/重影风险)"),
    ("pair_lag1_b6",
     {"MGPU_HOST_FG_K": "0", "HARNESS_HZ": "30",
      "MGPU_MARKER": "1", "MGPU_MARKER_READ": "1", "MGPU_WGC_LAGMARK": "1",
      "MGPU_HOST_BUFFERS": "6"},
     "配对/延迟 A/B：marker + LAGMARK=1 + buffers=6(安全基线)"),
    ("pair_lag0_b6",
     {"MGPU_HOST_FG_K": "0", "HARNESS_HZ": "30",
      "MGPU_MARKER": "1", "MGPU_MARKER_READ": "1", "MGPU_WGC_LAGMARK": "0",
      "MGPU_HOST_BUFFERS": "6", "MGPU_PAIR_PROTO": "v1"},
     "配对/延迟 A/B：marker + LAGMARK=0 + buffers=6 + pair v1"),
    # ★ 2026-12-16：配对协议版本化 —— v2 = lock_frame 风格 WGC 锚定 + 水位限发
    ("pair_v2_lag0_b6",
     {"MGPU_HOST_FG_K": "0", "HARNESS_HZ": "30",
      "MGPU_MARKER": "1", "MGPU_MARKER_READ": "1", "MGPU_WGC_LAGMARK": "0",
      "MGPU_HOST_BUFFERS": "6", "MGPU_PAIR_PROTO": "v2"},
     "配对协议 v2：WGC 锚定 + reanchor/水位限发 + LAGMARK=0 + buffers=6"),
    # ★ 2026-12-16：v2 miss 降级链(last-slot + FFX OF + 深度引导)—— 每 4 帧强制一次降级
    ("pair_v2_of_b6",
     {"MGPU_HOST_FG_K": "0", "HARNESS_HZ": "30",
      "MGPU_MARKER": "1", "MGPU_MARKER_READ": "1", "MGPU_WGC_LAGMARK": "0",
      "MGPU_HOST_BUFFERS": "6", "MGPU_PAIR_PROTO": "v2",
      "MGPU_PAIR_TEST_DEGRADE_EVERY": "4"},
     "配对协议 v2 miss 降级：last-slot + FFX OF + depth guide"),
    # 2026-12-16: full-pipeline synthetic moving pattern + GT MV/depth (ghost test)
    ("pat_lag0_b6",
     {"MGPU_HOST_FG_K": "0", "HARNESS_HZ": "30",
      "MGPU_MARKER": "1", "MGPU_MARKER_READ": "1", "MGPU_WGC_LAGMARK": "0",
      "MGPU_HOST_BUFFERS": "6", "MGPU_PAIR_PROTO": "v1", "MGPU_PF_DEPTH": "2",
      "MGPU_WGC_SETTLE_MS": "0",
      "MGPU_HARNESS_PATTERN": "1", "MGPU_HARNESS_NODATA": "1", "HARNESS_PAN_PX": "12"},
     "full pipeline pattern: lag0 settle0 depth2 + v1"),
    ("pat_lag1_b6",
     {"MGPU_HOST_FG_K": "0", "HARNESS_HZ": "30",
      "MGPU_MARKER": "1", "MGPU_MARKER_READ": "1", "MGPU_WGC_LAGMARK": "1",
      "MGPU_HOST_BUFFERS": "6", "MGPU_PAIR_PROTO": "v1", "MGPU_PF_DEPTH": "2",
      "MGPU_HARNESS_PATTERN": "1", "MGPU_HARNESS_NODATA": "1", "HARNESS_PAN_PX": "12"},
     "full pipeline pattern: lag1 depth2 + v1"),
    ("patm0",
     {"MGPU_HOST_FG_K": "0", "HARNESS_HZ": "30",
      "MGPU_MARKER": "1", "MGPU_MARKER_READ": "1", "MGPU_WGC_LAGMARK": "1",
      "MGPU_HOST_BUFFERS": "6", "MGPU_PAIR_PROTO": "v1", "MGPU_PF_DEPTH": "2",
      "MGPU_HARNESS_PATTERN": "1", "MGPU_HARNESS_NODATA": "1", "HARNESS_PAN_PX": "12",
      "HARNESS_MV_MODE": "0"},
     "pattern mv_mode 0 + lag1"),
    ("patm1",
     {"MGPU_HOST_FG_K": "0", "HARNESS_HZ": "30",
      "MGPU_MARKER": "1", "MGPU_MARKER_READ": "1", "MGPU_WGC_LAGMARK": "1",
      "MGPU_HOST_BUFFERS": "6", "MGPU_PAIR_PROTO": "v1", "MGPU_PF_DEPTH": "2",
      "MGPU_HARNESS_PATTERN": "1", "MGPU_HARNESS_NODATA": "1", "HARNESS_PAN_PX": "12",
      "HARNESS_MV_MODE": "1"},
     "pattern mv_mode 1 + lag1"),
    ("patm2",
     {"MGPU_HOST_FG_K": "0", "HARNESS_HZ": "30",
      "MGPU_MARKER": "1", "MGPU_MARKER_READ": "1", "MGPU_WGC_LAGMARK": "1",
      "MGPU_HOST_BUFFERS": "6", "MGPU_PAIR_PROTO": "v1", "MGPU_PF_DEPTH": "2",
      "MGPU_HARNESS_PATTERN": "1", "MGPU_HARNESS_NODATA": "1", "HARNESS_PAN_PX": "12",
      "HARNESS_MV_MODE": "2"},
     "pattern mv_mode 2 + lag1"),
    ("patm4",
     {"MGPU_HOST_FG_K": "0", "HARNESS_HZ": "30",
      "MGPU_MARKER": "1", "MGPU_MARKER_READ": "1", "MGPU_WGC_LAGMARK": "1",
      "MGPU_HOST_BUFFERS": "6", "MGPU_PAIR_PROTO": "v1", "MGPU_PF_DEPTH": "2",
      "MGPU_HARNESS_PATTERN": "1", "MGPU_HARNESS_NODATA": "1", "HARNESS_PAN_PX": "12",
      "HARNESS_MV_MODE": "4"},
     "pattern mv_mode 4 + lag1"),
    ("patm5",
     {"MGPU_HOST_FG_K": "0", "HARNESS_HZ": "30",
      "MGPU_MARKER": "1", "MGPU_MARKER_READ": "1", "MGPU_WGC_LAGMARK": "1",
      "MGPU_HOST_BUFFERS": "6", "MGPU_PAIR_PROTO": "v1", "MGPU_PF_DEPTH": "2",
      "MGPU_HARNESS_PATTERN": "1", "MGPU_HARNESS_NODATA": "1", "HARNESS_PAN_PX": "12",
      "HARNESS_MV_MODE": "5"},
     "pattern mv_mode 5 + lag1"),
    ("pat_real",
     {"MGPU_HOST_FG_K": "0", "HARNESS_HZ": "30",
      "MGPU_MARKER": "1", "MGPU_MARKER_READ": "1", "MGPU_WGC_LAGMARK": "1",
      "MGPU_HOST_BUFFERS": "6", "MGPU_PAIR_PROTO": "v1", "MGPU_PF_DEPTH": "2",
      "MGPU_HARNESS_PATTERN": "1", "MGPU_HARNESS_NODATA": "1", "HARNESS_PAN_PX": "12",
      "MGPU_OWN_REAL_ONLY": "1"},
     "pattern real-only baseline"),
    # ★ 2026-12-16：颜色流协议 A/B(wgc vs stream)+ 性能开销埋点统计
    ("colour_wgc_steady_30",
     {"MGPU_HOST_FG_K": "4", "HARNESS_HZ": "30", "MGPU_COLOUR_PROTO": "wgc"},
     "颜色流 A/B：WGC 基线(固定 k4 @30fps)"),
    ("colour_stream_steady_30",
     {"MGPU_HOST_FG_K": "4", "HARNESS_HZ": "30", "MGPU_COLOUR_PROTO": "stream",
      "MGPU_COLOUR_SLOTS": "16"},
     "颜色流 A/B：stream 协议(固定 k4 @30fps)"),
    ("colour_stream_steady_40",
     {"MGPU_HOST_FG_K": "3", "HARNESS_HZ": "40", "MGPU_COLOUR_PROTO": "stream",
      "MGPU_COLOUR_SLOTS": "16"},
     "颜色流 A/B：stream 协议(40fps 输入；实际 k 以 rate 行为准，带宽按 in 折算)"),
    ("colour_stream_auto_30",
     {"MGPU_HOST_FG_K": "0", "HARNESS_HZ": "30", "MGPU_COLOUR_PROTO": "stream",
      "MGPU_COLOUR_SLOTS": "16"},
     "颜色流 + 自动档 k @30fps(端到端回归)"),
    # ★ 2026-12-16：延迟 A/B —— WGC 开 marker(才产出 [lat])与 stream 同口径
    ("colour_wgc_marker_30",
     {"MGPU_HOST_FG_K": "4", "HARNESS_HZ": "30", "MGPU_COLOUR_PROTO": "wgc",
      "MGPU_MARKER": "1", "MGPU_MARKER_READ": "1", "MGPU_WGC_LAGMARK": "0"},
     "颜色流延迟 A/B：WGC + marker + LAGMARK=0(固定 k4 @30fps，与 stream 同 [lat] 口径)"),
    ("colour_wgc_marker_lag1_30",
     {"MGPU_HOST_FG_K": "4", "HARNESS_HZ": "30", "MGPU_COLOUR_PROTO": "wgc",
      "MGPU_MARKER": "1", "MGPU_MARKER_READ": "1", "MGPU_WGC_LAGMARK": "1"},
     "颜色流延迟 A/B：WGC + marker + LAGMARK=1(固定 k4 @30fps，安全基线对照)"),
    # ★ 2026-12-19：菜单/FG-off(producer 不 record；present hook 发 colour-only publication)
    ("colour_stream_menu_60",
     {"MGPU_HOST_FG_K": "0", "HARNESS_HZ": "60", "MGPU_COLOUR_PROTO": "stream",
      "MGPU_COLOUR_SLOTS": "16", "HARNESS_MENU": "1"},
     "颜色流 + 菜单模拟(HARNESS_MENU：无 record，只剩 Present；验 colour-only 1X 通路)"),
    # ★ 2026-12-19：颜色无损压缩 A/B(R10 full-frame fr，直写共享槽 / 消费端直解到 sink)
    ("colour_stream_fr_steady_30",
     {"MGPU_HOST_FG_K": "4", "HARNESS_HZ": "30", "MGPU_COLOUR_PROTO": "stream",
      "MGPU_COLOUR_IMPL": "fr", "MGPU_COLOUR_SLOTS": "16"},
     "颜色流压缩 A/B：stream + fr(固定 k4 @30fps)"),
    ("colour_stream_fr_menu_60",
     {"MGPU_HOST_FG_K": "0", "HARNESS_HZ": "60", "MGPU_COLOUR_PROTO": "stream",
      "MGPU_COLOUR_IMPL": "fr", "MGPU_COLOUR_SLOTS": "16", "HARNESS_MENU": "1"},
     "颜色流压缩 A/B：stream + fr + 菜单 colour-only(60fps)"),
    # ★ 2026-12-19：真机路径复现(RECORD_COPY=1 + 数据集真实 colour 循环 + stream + fr + packet)
    ("colour_stream_ds_cm1",
     {"MGPU_HOST_FG_K": "4", "HARNESS_HZ": "30", "MGPU_COLOUR_PROTO": "stream",
      "MGPU_COLOUR_SLOTS": "16", "MGPU_RECORD_COPY": "1", "MGPU_HARNESS_DATASET_COLOUR": "1"},
     "颜色流真机路径复现：RECORD_COPY=1 + FramePacket + fr + 真实 2077 colour 数据集"),
    # ★ 2026-12-19：视觉判断 —— v16 全部 150 帧循环(真实 colour+MV+depth；合成红块已删)
    #   warmup 需 >= 60s(加载 150x3 帧约 15GB)；建议 --warmup 75 --duration 60
    ("colour_ds_v16_loop",
     {"MGPU_HOST_FG_K": "4", "HARNESS_HZ": "30", "MGPU_COLOUR_PROTO": "stream",
      "MGPU_COLOUR_SLOTS": "16", "MGPU_RECORD_COPY": "1",
      "MGPU_HARNESS_DATASET_COLOUR": "1",
      "MGPU_HARNESS_DATA": DS_V16_RAW},
     "视觉判断：v16 全部 150 帧循环 + FG(k=4)，真实 colour/MV/depth"),
    # ★ 2026-12-19：性能 A/B —— MV/DP 分辨率档位(XeSS 4K 建议 coarse=33%；66%=middle)
    ("colour_ds_mv66_loop",
     {"MGPU_HOST_FG_K": "4", "HARNESS_HZ": "30", "MGPU_COLOUR_PROTO": "stream",
      "MGPU_COLOUR_SLOTS": "16", "MGPU_RECORD_COPY": "1",
      "MGPU_MV_SCALE_PCT": "66",
      "MGPU_HARNESS_DATASET_COLOUR": "1",
      "MGPU_HARNESS_DATA": DS_V16_RAW},
     "性能 A/B：v18_raw 150 帧 + stream+fr+packet，MV/DP=66%(middle)"),
    ("colour_ds_mv33_loop",
     {"MGPU_HOST_FG_K": "4", "HARNESS_HZ": "30", "MGPU_COLOUR_PROTO": "stream",
      "MGPU_COLOUR_SLOTS": "16", "MGPU_RECORD_COPY": "1",
      "MGPU_MV_SCALE_PCT": "33",
      "MGPU_HARNESS_DATASET_COLOUR": "1",
      "MGPU_HARNESS_DATA": DS_V16_RAW},
     "性能 A/B：v18_raw 150 帧 + stream+fr+packet，MV/DP=33%(coarse)"),
    ("colour_ds_raw_loop",
     {"MGPU_HOST_FG_K": "4", "HARNESS_HZ": "30", "MGPU_COLOUR_PROTO": "stream",
      "MGPU_COLOUR_SLOTS": "16", "MGPU_RECORD_COPY": "1",
      "MGPU_COLOUR_IMPL": "raw",
      "MGPU_HARNESS_DATASET_COLOUR": "1",
      "MGPU_HARNESS_DATA": DS_V16_RAW},
     "性能 A/B：v18_raw 150 帧 + stream+raw 颜色(33MB 跨卡拷贝，无 fr 解码)"),
    # ★ 2026-12-19：性能上限验证 —— 去掉 harness 的 0.9×work 垫片(输入恢复真 30fps)，
    #   验证显示卡在 raw 颜色下能否稳 120(out_real≈out_decl≈120)
    ("colour_ds_nopad_loop",
     {"MGPU_HOST_FG_K": "4", "HARNESS_HZ": "30", "MGPU_COLOUR_PROTO": "stream",
      "MGPU_COLOUR_SLOTS": "16", "MGPU_RECORD_COPY": "1",
      "HARNESS_WORK_FRAC": "0",
      "MGPU_HARNESS_DATASET_COLOUR": "1",
      "MGPU_HARNESS_DATA": DS_V16_RAW},
     "性能上限：v18_raw 150 帧 + raw 颜色 + 无 work 垫片(输入 30fps)"),
    # ★ 2026-12-19：对照 —— 同一数据集走 **WGC 颜色**(无共享颜色环)+ 相同真实 MV/DP/元数据
    ("colour_wgc_ds_loop",
     {"MGPU_HOST_FG_K": "4", "HARNESS_HZ": "30", "MGPU_COLOUR_PROTO": "wgc",
      "MGPU_HARNESS_DATASET_COLOUR": "1",
      "MGPU_HARNESS_DATA": DS_V16_RAW},
     "对照：同一数据集走 WGC 颜色通道(不共享颜色环)+ 真实 MV/depth/元数据"),
    # ★ 2026-12-19：视觉/性能 —— v18 真实数据 + WGC 默认(borrow)+ marker + LAGMARK=0
    ("colour_wgc_ds_marker_loop",
     {"MGPU_HOST_FG_K": "4", "HARNESS_HZ": "30", "MGPU_COLOUR_PROTO": "wgc",
      "MGPU_HARNESS_DATASET_COLOUR": "1",
      "MGPU_MARKER": "1", "MGPU_MARKER_READ": "1", "MGPU_WGC_LAGMARK": "0",
      "MGPU_HARNESS_DATA": DS_V16_RAW},
     "视觉/性能：v18_raw 150 帧循环 + WGC 颜色 + marker/LAGMARK=0(borrow 默认)"),
    # ★ 2026-12-19：P2 输入队列 A/B 关闭(回退 next_latest 只取最新帧)
    ("colour_wgc_ds_marker_noq_loop",
     {"MGPU_HOST_FG_K": "4", "HARNESS_HZ": "30", "MGPU_COLOUR_PROTO": "wgc",
      "MGPU_HARNESS_DATASET_COLOUR": "1",
      "MGPU_MARKER": "1", "MGPU_MARKER_READ": "1", "MGPU_WGC_LAGMARK": "0",
      "MGPU_WGC_QUEUE": "0",
      "MGPU_HARNESS_DATA": DS_V16_RAW},
     "对照：v18 + WGC LAGMARK=0 + 输入队列关闭(next_latest)"),
    # ★ 2026-12-19：lane 修复后无采样验证(视觉/性能)
    ("colour_wgc_ds_marker_lane_loop",
     {"MGPU_HOST_FG_K": "4", "HARNESS_HZ": "30", "MGPU_COLOUR_PROTO": "wgc",
      "MGPU_HARNESS_DATASET_COLOUR": "1",
      "MGPU_MARKER": "1", "MGPU_MARKER_READ": "1", "MGPU_WGC_LAGMARK": "0",
      "MGPU_WGC_LANE": "1",
      "MGPU_HARNESS_DATA": DS_V16_RAW},
     "验证：v18 + WGC lane=1(无采样)"),
    # ★ 2026-12-19：验证实验 —— WGC 内容 vs 数据集指纹(lane on/off)
    ("colour_wgc_ds_verify_lane_loop",
     {"MGPU_HOST_FG_K": "4", "HARNESS_HZ": "30", "MGPU_COLOUR_PROTO": "wgc",
      "MGPU_HARNESS_DATASET_COLOUR": "1",
      "MGPU_MARKER": "1", "MGPU_MARKER_READ": "1", "MGPU_WGC_LAGMARK": "0",
      "MGPU_WGC_LANE": "1", "MGPU_WGC_VERIFY": "1", "MGPU_WGC_VERIFY_MVDP": "1", "MGPU_WGC_VERIFY_MAX": "600",
      "MGPU_HARNESS_DATA": DS_V16_RAW},
     "验证：WGC lane=1 内容指纹 vs 数据集"),
    ("colour_wgc_ds_verify_nolane_loop",
     {"MGPU_HOST_FG_K": "4", "HARNESS_HZ": "30", "MGPU_COLOUR_PROTO": "wgc",
      "MGPU_HARNESS_DATASET_COLOUR": "1",
      "MGPU_MARKER": "1", "MGPU_MARKER_READ": "1", "MGPU_WGC_LAGMARK": "0",
      "MGPU_WGC_LANE": "0", "MGPU_WGC_VERIFY": "1", "MGPU_WGC_VERIFY_MVDP": "1", "MGPU_WGC_VERIFY_MAX": "600",
      "MGPU_HARNESS_DATA": DS_V16_RAW},
     "验证：WGC lane=0 内容指纹 vs 数据集"),
    # ★ 2026-12-19：LAGMARK=1 视觉 A/B(延迟多一拍，marker 延后一帧读)
    ("colour_wgc_ds_marker_lag1_loop",
     {"MGPU_HOST_FG_K": "4", "HARNESS_HZ": "30", "MGPU_COLOUR_PROTO": "wgc",
      "MGPU_HARNESS_DATASET_COLOUR": "1",
      "MGPU_MARKER": "1", "MGPU_MARKER_READ": "1", "MGPU_WGC_LAGMARK": "1",
      "MGPU_HARNESS_DATA": DS_V16_RAW},
     "视觉/性能：v18_raw 150 帧循环 + WGC 颜色 + marker/LAGMARK=1(borrow 默认)"),
    # ★ 2026-12-19：prefetch 修复后的性能优化 A/B —— PF_THREAD=1(worker 与 present 并行)
    ("colour_wgc_ds_marker_pf1_loop",
     {"MGPU_HOST_FG_K": "4", "HARNESS_HZ": "30", "MGPU_COLOUR_PROTO": "wgc",
      "MGPU_HARNESS_DATASET_COLOUR": "1",
      "MGPU_MARKER": "1", "MGPU_MARKER_READ": "1", "MGPU_WGC_LAGMARK": "0",
      "MGPU_PF_THREAD": "1", "MGPU_PF_DEPTH": "1",
      "MGPU_HARNESS_DATA": DS_V16_RAW},
     "优化A/B：v18 + WGC LAGMARK=0 + PF_THREAD=1 depth=1(棘轮默认->2)"),
    ("colour_wgc_ds_marker_pf2_loop",
     {"MGPU_HOST_FG_K": "4", "HARNESS_HZ": "30", "MGPU_COLOUR_PROTO": "wgc",
      "MGPU_HARNESS_DATASET_COLOUR": "1",
      "MGPU_MARKER": "1", "MGPU_MARKER_READ": "1", "MGPU_WGC_LAGMARK": "0",
      "MGPU_PF_THREAD": "1", "MGPU_PF_DEPTH": "2",
      "MGPU_HARNESS_DATA": DS_V16_RAW},
     "优化A/B：v18 + WGC LAGMARK=0 + PF_THREAD=1 depth=2(固定无棘轮)"),
    # ★ 2026-12-19：修复后关键路径优化 —— MV/DP 降档 33%(槽/解码/编码 3× 减负)
    ("colour_wgc_ds_marker_mv33_loop",
     {"MGPU_HOST_FG_K": "4", "HARNESS_HZ": "30", "MGPU_COLOUR_PROTO": "wgc",
      "MGPU_HARNESS_DATASET_COLOUR": "1",
      "MGPU_MARKER": "1", "MGPU_MARKER_READ": "1", "MGPU_WGC_LAGMARK": "0",
      "MGPU_MV_SCALE_PCT": "33",
      "MGPU_HARNESS_DATA": DS_V16_RAW},
     "优化A/B：v18 + WGC LAGMARK=0 + MV/DP=33%(coarse)"),
    # ================= ★ 2026-12-25（82）：FG 门控复现台场景族 =================
    #   公共 env 见 FG_GATE_ENV；这些 tag 跑完自动调用 verify_fg_gate_harness.py 判定。
    ("gate_flap_fast",
     {"HARNESS_FG_GATE_SCRIPT": "300,200,0", "HARNESS_FG_GATE_WARMUP_MS": "8000"},
     "短门控抖动 300on/200off（<off-grace 1500）：软宽限下不应停/重启 worker"),
    ("gate_flap_burst",
     {"HARNESS_FG_GATE_SCRIPT": "350,250,8", "HARNESS_FG_GATE_WARMUP_MS": "8000"},
     "8 连短抖动 burst(350/250) 后保持 on：验证持续抖动/恢复无重启"),
    ("gate_flap_long",
     {"HARNESS_FG_GATE_SCRIPT": "6000,4500,2", "HARNESS_FG_GATE_WARMUP_MS": "8000"},
     "长 on/off(6s/4.5s x2)：off 超 grace -> epoch/停 worker/重拉恢复"),
    ("menu_burst",
     {"HARNESS_FG_SCRIPT": "on:4000,off:800,on:1000,off:800,on:1000,off:800,"
                           "on:1000,off:2200,on:6000,off:600,on:4000"},
     "菜单快速开关 burst(800ms) + 一次 2200ms 长菜单：软/硬路径混合后恢复"),
    ("loading_stall",
     {"HARNESS_PRESENT_STALL_SCRIPT": "11000:3000"},
     "加载冻结：present/tag 停 3s（no-evidence 超时）后恢复并重新 ACTIVE"),
    ("size_switch",
     {"HARNESS_SIZE_SCRIPT": "3840,2160,3840,2160,3840,2160:150;"
                             "2560,1440,2560,1440,2560,1440:150;"
                             "3840,2160,3840,2160,3840,2160:150",
      "HARNESS_FG_GATE_SCRIPT": "6000,800,2", "HARNESS_FG_GATE_WARMUP_MS": "4000",
      "MGPU_RESTART_ON_LAYOUT": "1"},
     "动态尺寸 4K<->1440 + 短门控：触发 layout change(exit 42)/respawn 并恢复"),
    # ================= ★ 2026-12-25（84 §25.4）：事件总线场景族 =================
    #   公共 env 见 BUS_ENV；跑完自动调用 verify_fg_events.py 判定（[sup]/[host] bus: 行）。
    ("ev_flap_coalesce",
     {"HARNESS_FG_GATE_SCRIPT": "300,200,0", "HARNESS_FG_GATE_WARMUP_MS": "5000"},
     "bus/stream: 门控抖动 300on/200off → 期望零 session 边沿（spawn=1、pause/resume=0）"),
    ("ev_flap_burst",
     {"HARNESS_FG_GATE_SCRIPT": "350,250,8", "HARNESS_FG_GATE_WARMUP_MS": "5000"},
     "bus/stream: 8 连门控抖动(350/250) → 零 session 边沿、pause/resume=0"),
    ("ev_menu_burst",
     {"HARNESS_FG_SCRIPT": "on:6000,off:2500,on:3000,off:2500,on:4000"},
     "bus/stream: 菜单级 off(2.5s>grace) → 每边沿 1x Pause/Resume、同 sid、不重拉"),
    ("ev_long_off_teardown",
     {"HARNESS_FG_SCRIPT": "on:4000,off:6500,on:8000",
      "MGPU_FG_STANDBY_TEARDOWN_MS": "3000"},
     "bus/stream: 长 off(>standby 3s) → EvSessionEnd 回收 → 开新 sid 会话"),
    ("ev_1x_standby",
     {"HARNESS_FG_SCRIPT": "on:5000,off:3000,on:6000,off:3000,on:4000"},
     "bus/stream: 真 off/on → 1X 保活（每边沿 1 次 Pause/Resume、同 sid、不重拉）"),
    ("ev_geometry",
     # 第一段 300 帧(≈10s) 让消费端先进入稳态（out_meas 窗口可用），再切 1440p
     {"HARNESS_SIZE_SCRIPT": "3840,2160,3840,2160,3840,2160:300;"
                             "2560,1440,2560,1440,2560,1440:450",
      "HARNESS_FG_SCRIPT": "on:20000", "MGPU_RESTART_ON_LAYOUT": "1",
      "HARNESS_NO_D3D12_DEBUG": "1",  # bench: D3D12 调试层会在 ResizeBuffers 抛 0x87D
      "MGPU_BUS_INPROC_RESET": "1",  # ★ 85 §9 (P2)：EvResetLayout 进程内重置（不 exit42）
      "MGPU_HARNESS_HUDLESS": "0"},
     "bus/stream: 运行中 4K<->1440 → EvResetLayout → in-proc canvas 重建(不重启 worker) → gen+1 → ACTIVE"),
    ("ev_worker_kill",
     {"HARNESS_FG_SCRIPT": "on:20000",
      "MGPU_FG_HOT_STANDBY": "1"},   # ★ 85 §16：打开热备槽 → 被杀后提升热备（standby reuse hot swap）
     "bus/stream: 杀 worker 子进程 → EvResetSession + 同 sid 重拉 → ACTIVE"),
    ("ev_loading_stall",
     {"HARNESS_PRESENT_STALL_SCRIPT": "8000:3000", "HARNESS_FG_SCRIPT": "on:20000"},
     "bus/stream: 3s 不出帧（stall）→ 会话不拆、不重拉，恢复后继续"),
    ("ev_consumer_kill",
     {"HARNESS_FG_SCRIPT": "on:20000"},
     "bus/stream: 杀 consumer supervisor（S）→ worker 被 Job Object 回收"),
    ("consumer_kill",
     {"MGPU_HARNESS_PATTERN": "1"},
     "运行中强杀 worker：supervisor crash-retry(<=5) 同 epoch 重拉并恢复 ACTIVE"),
    # ★ 2026-12-19：动态尺寸复现台(v18_raw 数据集，生产端降采样模拟)
    #   size script = outW,outH,mvW,mvH,dpW,dpH:frames;... (段间 分号, 按帧循环，段切换时重建 swapchain/纹理)
    ("ds_dyn_mv_sizes",
     {"MGPU_HOST_FG_K": "4", "HARNESS_HZ": "30", "MGPU_COLOUR_PROTO": "wgc",
      "MGPU_MARKER": "1", "MGPU_MARKER_READ": "1", "MGPU_WGC_LAGMARK": "0",
      "MGPU_OWN_DIAG": "1",
      "MGPU_WGC_LANE": "1", "MGPU_HARNESS_DATASET_COLOUR": "1",
      "MGPU_HARNESS_MAX_FRAMES": "48",
      "HARNESS_SIZE_SCRIPT": "3840,2160,3840,2160,3840,2160:60;3840,2160,2560,1440,2560,1440:60;3840,2160,2227,1253,2227,1253:60;3840,2160,3840,2160,3840,2160:60",
      "MGPU_HARNESS_DATA": DS_V16_RAW},
     "动态 MV/DP 尺寸(4K<->2560x1440<->2227x1253，输出 4K 固定)+ WGC lane1"),
    ("ds_dyn_mv_pf1_lane1",
     {"MGPU_HOST_FG_K": "4", "HARNESS_HZ": "30", "MGPU_COLOUR_PROTO": "wgc",
      "MGPU_MARKER": "1", "MGPU_MARKER_READ": "1", "MGPU_WGC_LAGMARK": "0",
      "MGPU_WGC_LANE": "1", "MGPU_WGC_PROFILE": "lowlat",
      "MGPU_PF_THREAD": "1", "MGPU_PF_DEPTH": "1",
      "MGPU_HARNESS_DATASET_COLOUR": "1", "MGPU_HARNESS_MAX_FRAMES": "48",
      "HARNESS_SIZE_SCRIPT": "3840,2160,3840,2160,3840,2160:60;3840,2160,2560,1440,2560,1440:60;3840,2160,2227,1253,2227,1253:60;3840,2160,3840,2160,3840,2160:60",
      "MGPU_HARNESS_DATA": DS_V16_RAW},
     "动态 MV/DP 尺寸 + PF_THREAD=1(worker 线程 ring 重开 + ring_mu)"),
    ("ds_dyn_colour_out",
     {"MGPU_HOST_FG_K": "4", "HARNESS_HZ": "30", "MGPU_COLOUR_PROTO": "wgc",
      "MGPU_MARKER": "1", "MGPU_MARKER_READ": "1", "MGPU_WGC_LAGMARK": "0",
      "MGPU_WGC_LANE": "1", "MGPU_HARNESS_DATASET_COLOUR": "1",
      "MGPU_HARNESS_MAX_FRAMES": "48",
      "HARNESS_SIZE_SCRIPT": "3840,2160,3840,2160,3840,2160:60;2560,1440,2560,1440,2560,1440:60;3840,2160,3840,2160,3840,2160:60",
      "MGPU_HARNESS_DATA": DS_V16_RAW},
     "动态颜色/输出尺寸(4K<->2K：ResizeBuffers/窗口/WGC pool/ColourBridge source 重建)"),
    ("ds_dyn_mixed_pf1",
     {"MGPU_HOST_FG_K": "4", "HARNESS_HZ": "30", "MGPU_COLOUR_PROTO": "wgc",
      "MGPU_MARKER": "1", "MGPU_MARKER_READ": "1", "MGPU_WGC_LAGMARK": "0",
      "MGPU_WGC_LANE": "1", "MGPU_WGC_PROFILE": "lowlat",
      "MGPU_PF_THREAD": "1", "MGPU_PF_DEPTH": "1",
      "MGPU_HARNESS_DATASET_COLOUR": "1", "MGPU_HARNESS_MAX_FRAMES": "48",
      "HARNESS_SIZE_SCRIPT": "3840,2160,3840,2160,3840,2160:60;3840,2160,2560,1440,2560,1440:60;2560,1440,2227,1253,2227,1253:60;3840,2160,3840,2160,3840,2160:60",
      "MGPU_HARNESS_DATA": DS_V16_RAW},
     "混合动态：输出 4K->2K + MV/DP 3840->2560->2227 + PF_THREAD=1"),
    ("ds_no_mv",
     {"MGPU_HOST_FG_K": "4", "HARNESS_HZ": "30", "MGPU_COLOUR_PROTO": "wgc",
      "MGPU_MARKER": "1", "MGPU_MARKER_READ": "1", "MGPU_WGC_LAGMARK": "0",
      "MGPU_WGC_LANE": "1", "MGPU_HARNESS_DATASET_COLOUR": "1",
      "MGPU_HARNESS_MAX_FRAMES": "48", "HARNESS_NO_MV": "1",
      "MGPU_HARNESS_DATA": DS_V16_RAW},
     "特殊情况：生产端完全不提供 MV(consumer 应回 1X，无崩溃)"),
    ("ds_no_depth",
     {"MGPU_HOST_FG_K": "4", "HARNESS_HZ": "30", "MGPU_COLOUR_PROTO": "wgc",
      "MGPU_MARKER": "1", "MGPU_MARKER_READ": "1", "MGPU_WGC_LAGMARK": "0",
      "MGPU_WGC_LANE": "1", "MGPU_HARNESS_DATASET_COLOUR": "1",
      "MGPU_HARNESS_MAX_FRAMES": "48", "HARNESS_NO_DEPTH": "1",
      "MGPU_HARNESS_DATA": DS_V16_RAW},
     "特殊情况：生产端完全不提供 Depth(consumer 应回 1X，无崩溃)"),
    ("ds_drop_mv_every",
     {"MGPU_HOST_FG_K": "4", "HARNESS_HZ": "30", "MGPU_COLOUR_PROTO": "wgc",
      "MGPU_MARKER": "1", "MGPU_MARKER_READ": "1", "MGPU_WGC_LAGMARK": "0",
      "MGPU_WGC_LANE": "1", "MGPU_HARNESS_DATASET_COLOUR": "1",
      "MGPU_HARNESS_MAX_FRAMES": "48", "HARNESS_DROP_MV_EVERY": "7",
      "MGPU_HARNESS_DATA": DS_V16_RAW},
     "特殊情况：每 7 帧丢 1 帧 MV(配对 gap / 1X 回退，应无崩溃)"),
    ("ds_mvdp_mismatch",
     {"MGPU_HOST_FG_K": "4", "HARNESS_HZ": "30", "MGPU_COLOUR_PROTO": "wgc",
      "MGPU_MARKER": "1", "MGPU_MARKER_READ": "1", "MGPU_WGC_LAGMARK": "0",
      "MGPU_WGC_LANE": "1", "MGPU_HARNESS_DATASET_COLOUR": "1",
      "MGPU_HARNESS_MAX_FRAMES": "48", "HARNESS_MV_DP_MISMATCH": "1",
      "MGPU_HARNESS_DATA": DS_V16_RAW},
     "特殊情况：MV 与 Depth 尺寸不一致(producer 应拒绝记录并安全回退)"),
    ("ds_dyn_mismatch",
     {"MGPU_HOST_FG_K": "4", "HARNESS_HZ": "30", "MGPU_COLOUR_PROTO": "wgc",
      "MGPU_MARKER": "1", "MGPU_MARKER_READ": "1", "MGPU_WGC_LAGMARK": "0",
      "MGPU_WGC_LANE": "1", "MGPU_HARNESS_DATASET_COLOUR": "1",
      "MGPU_HARNESS_MAX_FRAMES": "48",
      "HARNESS_SIZE_SCRIPT": "3840,2160,3840,2160,3840,2160:60;3840,2160,2560,1440,2227,1253:60;3840,2160,2560,1440,2560,1440:60;3840,2160,3840,2160,3840,2160:60",
      "MGPU_HARNESS_DATA": DS_V16_RAW},
     "动态 + 异常：4K/匹配 -> 2560/2227 不一致 -> 2560/2560 恢复 -> 4K/4K 恢复"),
]

PURGE = [
    "MGPU_TRANSPORT_MODE", "MGPU_TRANSPORT", "MGPU_MV_LANE", "MGPU_DP_LANE",
    "MGPU_UI_LANE", "MGPU_MV_PROTO", "MGPU_DP_PROTO", "MGPU_UI_PROTO",
    "MGPU_FR_CODEC", "MGPU_MV_SCALE_PCT", "MGPU_XM_SLOTS", "MGPU_MV_RAW",
    "MGPU_UI_IMPL", "MGPU_MV_IMPL", "MGPU_DP_IMPL", "MGPU_FR_DELTA",
    "MGPU_HARNESS_HUDLESS", "MGPU_HOST_FG_K", "MGPU_DEPTH_FP16",
    "MGPU_MARKER", "MGPU_MARKER_READ", "MGPU_WGC_LAGMARK", "MGPU_PF_THREAD",
    "MGPU_PAIR_PROTO", "MGPU_PAIR_FLAGS", "MGPU_PAIR_MISS", "MGPU_PAIR_TEST_DEGRADE_EVERY",
    "MGPU_HARNESS_PATTERN", "MGPU_HARNESS_NODATA", "HARNESS_PAN_PX", "HARNESS_MV_MODE",
    "MGPU_COLOUR_DIRECT_SRV", "MGPU_COLOUR_D11",
    "MGPU_COLOUR_PROTO", "MGPU_COLOUR_SLOTS",   # ★ 2026-12-16：颜色流协议(wgc/stream)
    "MGPU_HUDLESS_LUT",
    "MGPU_LUT_EVERY", "MGPU_PF_DEPTH", "MGPU_CREDIT", "MGPU_HAS_LIMITER", "MGPU_HOST_BUFFERS",
    "MGPU_FSR_REGULATE",
    "HARNESS_HZ", "HARNESS_HZ_SCRIPT", "HARNESS_HZ_JITTER", "HARNESS_HZ_SEED",
    "HARNESS_GPU_LOAD_COPIES", "HARNESS_PRESENT_SYNC",
    "HARNESS_WORK_MS", "HARNESS_WORK_FRAC",
    "MGPU_UI_PATCH", "MGPU_TAG_HUDLESS", "MGPU_MFG_PORT", "MGPU_OWN_UI_MODE",
    "HARNESS_MENU",   # ★ 2026-12-19：菜单模拟(无 record)
    "MGPU_COLOUR_IMPL",   # ★ 2026-12-19：颜色压缩 A/B(raw|fr)
    "MGPU_HARNESS_DATA",  # ★ 2026-12-19：数据集目录(逐帧数据循环；exclude 防串场)
    "HARNESS_SIZE_SCRIPT", "MGPU_HARNESS_MAX_FRAMES", "HARNESS_NO_MV", "HARNESS_NO_DEPTH",
    "HARNESS_DROP_MV_EVERY", "HARNESS_DROP_DEPTH_EVERY", "HARNESS_MV_DP_MISMATCH",
    "MGPU_WGC_LANE", "MGPU_WGC_PROFILE", "MGPU_WGC_QUEUE", "MGPU_DROP_SR_LANE_MV",
    "MGPU_RESTART_ON_LAYOUT", "MGPU_OWN_RECREATE", "MGPU_XEFG_COLD_RELOAD",
    # ★ 2026-12-25（82）：FG 门控场景族
    "HARNESS_FG_SCRIPT", "HARNESS_FG_GATE_SCRIPT", "HARNESS_FG_GATE_WARMUP_MS",
    "HARNESS_PRESENT_STALL_SCRIPT",
    "MGPU_FG_OFF_GRACE_MS", "MGPU_FG_STOP_GRACE_MS",
    "MGPU_OWN_ASYNC", "MGPU_OWN_STREAM_EXEC", "MGPU_OWN_WAITABLE",
    "MGPU_OWN_DEPTH_INV", "MGPU_K_CEILING", "MGPU_FR_CSO_DIR",
    "MGPU_DUMP_1X_FRAMES", "MGPU_DUMP_1X_DIR", "MGPU_MARKER_READ",
    "MGPU_COLOUR_POST_PRESENT", "MGPU_FLIP_TRACE", "MGPU_PACING_TRACE",
]


def run(args, **kw):
    return subprocess.run(args, capture_output=True, text=True, errors="replace", **kw)


def proc_running(exe):
    r = run(["tasklist", "/FI", "IMAGENAME eq " + exe, "/NH"])
    return exe.lower() in (r.stdout or "").lower()


def kill(exe, force):
    run(["taskkill"] + (["/F"] if force else []) + ["/IM", exe])


def stop_graceful(exe, timeout_s=12.0):
    if not proc_running(exe):
        return True
    kill(exe, force=False)
    t0 = time.time()
    while time.time() - t0 < timeout_s:
        if not proc_running(exe):
            return True
        time.sleep(0.5)
    kill(exe, force=True)
    time.sleep(0.5)
    return False


def summarize_run(rdir, marker_on=False):
    """跑完打印判据：out / k 分布 / 换档次数 / mk_ready / drainfail / lane。"""
    log = os.path.join(rdir, "harness_consumer.log")
    lines = []
    if os.path.isfile(log):
        with open(log, "r", encoding="utf-8", errors="replace") as f:
            lines = f.read().splitlines()
    rates = []
    for l in lines:
        if l.startswith("[host] rate="):
            m = re.search(r"in=([0-9.]+) out_decl=([0-9.]+) out_meas=([0-9.]+).*? k=([0-9]+)", l)
            if m:
                rates.append((float(m.group(1)), float(m.group(2)),
                              float(m.group(3)), int(m.group(4))))
    kcount, k_out = {}, {}
    for in_hz, out_decl, out_meas, k in rates:
        kcount[k] = kcount.get(k, 0) + 1
        k_out.setdefault(k, []).append(out_meas)
    ctl = sum(1 for l in lines if l.startswith("[host] ctl RUN"))
    fsm = [l for l in lines if l.startswith("[fsm]")]
    mk_ok = sum(1 for l in fsm if "mk_ready=1" in l)
    own_setk = sum(1 for l in lines if l.startswith("[own] set_k"))
    dev_rm = sum(1 for l in lines if "device removed" in l.lower())
    m_ok = m_fail = None
    for l in lines:
        m = re.search(r"\[wgc\] marker decode: ok=(\d+) fail=(\d+)", l)
        if m:
            m_ok, m_fail = int(m.group(1)), int(m.group(2))
    pair2 = [l.strip() for l in lines if l.startswith("[pair2]")]
    latl = []
    for l in lines:
        if l.startswith("[lat]"):
            m = re.search(r"wgc_cap=([0-9.]+)ms.*?real_at_present=([0-9.]+)ms", l)
            if m:
                latl.append((float(m.group(1)), float(m.group(2))))
    lanes = ""
    for l in lines:
        if "[host] plan:" in l and "mv(" in l:
            lanes = l.strip()

    perf = []
    csvp = os.path.join(rdir, "perf_consumer.csv")
    if os.path.isfile(csvp):
        try:
            with open(csvp, "r", encoding="utf-8", errors="replace") as f:
                perf = list(csv.DictReader(f))
        except Exception:
            perf = []
    # ★ 2026-12-25（82）：worker 重启会重开 perf_consumer.csv（重复表头）→ 逐行容错，
    #   不能整表 float()（否则表头行抛 ValueError 打断整个判定）。
    outs, decls, dfs, pms, stv = [], [], [], [], []
    for r in perf:
        try:
            if r.get("out_per_s"):
                outs.append(float(r["out_per_s"]))
            if r.get("out_decl_per_s"):
                decls.append(float(r["out_decl_per_s"]))
            if r.get("drainfail"):
                dfs.append(int(float(r["drainfail"])))
            if r.get("pairmiss"):
                pms.append(int(float(r["pairmiss"])))
            if r.get("starve"):
                stv.append(int(float(r["starve"])))
        except (ValueError, TypeError):
            continue

    print("  -- summary --", flush=True)
    if lanes:
        print("  %s" % lanes[:200], flush=True)
    if outs:
        # out_per_s = 实测上屏帧率(ΔPresentCount/Δt，RTSS 口径)；out_decl_per_s = in×k 名义值
        print("  perf: windows=%d out_real_mean=%.1f out_real_med=%.1f min=%.1f max=%.1f"
              % (len(outs), statistics.mean(outs), statistics.median(outs),
                 min(outs), max(outs)), flush=True)
        if decls:
            dm = statistics.mean(decls)
            rm = statistics.mean(outs)
            flag = "  [MISMATCH decl!=real]" if dm > 1.0 and rm < 0.85 * dm else ""
            print("  perf: out_decl_mean=%.1f (decl/real=%.2f)%s"
                  % (dm, rm / dm if dm > 0.0 else 0.0, flag), flush=True)
        print("  perf: drainfail/10s=%.0f pairmiss=%d starve=%d"
              % (statistics.mean(dfs) if dfs else 0, sum(pms), sum(stv)), flush=True)
    if rates:
        in_mean = statistics.mean(r[0] for r in rates)
        out_decl_mean = statistics.mean(r[1] for r in rates)
        out_meas_mean = statistics.mean(r[2] for r in rates)
        ks = " ".join("k%d=%d(%.0f%%,out_real=%.1f)"
                      % (k, n, 100.0 * n / len(rates),
                         statistics.mean(k_out[k]))
                      for k, n in sorted(kcount.items()))
        print("  rate: sec=%d in_mean=%.1f out_real_mean=%.1f out_decl_mean=%.1f | %s"
              % (len(rates), in_mean, out_meas_mean, out_decl_mean, ks), flush=True)
    if fsm:
        print("  fsm: mk_ready=1 %.0f%% | ctl transitions=%d | own set_k=%d | dev_removed=%d"
              % (100.0 * mk_ok / len(fsm), ctl, own_setk, dev_rm), flush=True)
    if pair2:
        print("  %s" % pair2[-1][:200], flush=True)
    if latl:
        print("  lat: windows=%d wgc_cap_mean=%.1fms real_at_present_mean=%.1fms"
              % (len(latl), statistics.mean(x[0] for x in latl),
                 statistics.mean(x[1] for x in latl)), flush=True)
    if m_ok is not None:
        flag = "  [MARKER DECODE FAIL]" if (marker_on and m_ok == 0) else ""
        print("  wgc marker decode: ok=%d fail=%d%s" % (m_ok, m_fail, flag), flush=True)
    elif marker_on:
        print("  wgc marker decode: (no line yet)  [MARKER DECODE FAIL]", flush=True)

    # ★ 2026-12-16：颜色流协议/性能开销埋点(producer + consumer + perf_stage.csv)
    if True:
        colp, colc = [], []
        prodlog = os.path.join(rdir, "xess_mfg_producer.log")
        if os.path.isfile(prodlog):
            try:
                with open(prodlog, "r", encoding="utf-8", errors="replace") as f:
                    for l in f:
                        if "[colour] stream(P)" in l:
                            colp.append(l.strip())
            except Exception:
                pass
        colc = [l.strip() for l in lines if l.startswith("[colour] stream(C)")]
        cproto = "?"
        for l in lines:
            if l.startswith("[host] plan:") and "colour(" in l:
                m = re.search(r"colour\(p(\d+)", l)
                if m:
                    cproto = {"4": "wgc", "5": "stream"}.get(m.group(1), m.group(1))
        def last_re(ls, pat):
            v = None
            for s in ls:
                m2 = re.search(pat, s)
                if m2:
                    v = m2.group(1)
            return v
        frc = []
        if os.path.isfile(prodlog):
            try:
                with open(prodlog, "r", encoding="utf-8", errors="replace") as f:
                    for l in f:
                        if "[fr] coded colour" in l:
                            frc.append(l.strip())
            except Exception:
                pass
        if colp or colc:
            print("  colour: proto=%s" % cproto, flush=True)
            if frc:
                print("    fr_coded: %s" % frc[-1][-180:], flush=True)
            if colp:
                print("    prod: windows=%d bytes_mb/s=%s bw_mb/s=%s cpu_us=%s cpu_max_us=%s slots=%s colour_only=%s" % (
                    len(colp), last_re(colp, r"bytes_mb=([0-9.]+)"),
                    last_re(colp, r"bw_mb_s=([0-9.]+)"),
                    last_re(colp, r"cpu_us=([0-9.]+)"),
                    last_re(colp, r"cpu_max_us=([0-9]+)"),
                    last_re(colp, r"slots=([0-9]+)"),
                    last_re(colp, r"colour_only=([0-9]+)")), flush=True)
            if colc:
                print("    cons: windows=%d age_ms=%s age_max_ms=%s copy_cpu_us=%s copy_max_us=%s bytes_mb/s=%s fail=%s" % (
                    len(colc), last_re(colc, r"age_ms=([0-9.]+)"),
                    last_re(colc, r"age_max=([0-9]+)"),
                    last_re(colc, r"cpu_us=([0-9.]+)"),
                    last_re(colc, r"cpu_max_us=([0-9]+)"),
                    last_re(colc, r"bytes_mb_s=([0-9.]+)"),
                    last_re(colc, r"fail=([0-9]+)")), flush=True)
        stage_rows = {}
        stagep = os.path.join(rdir, "perf_stage.csv")
        if os.path.isfile(stagep):
            try:
                with open(stagep, "r", encoding="utf-8", errors="replace") as f:
                    for r in csv.DictReader(f):
                        if r.get("side") and r.get("stage"):
                            stage_rows[(r["side"], r["stage"])] = r.get("us_per_frame")
            except Exception:
                pass
        if stage_rows:
            keys = ["enc_mv", "enc_dp", "col", "col_cpu", "enc_tail",
                    "conv", "dec_up2", "hud", "pres_copy", "pres_exec", "col_stream_cpu"]
            parts = ["%s/%s=%s" % (sd, st, stage_rows[(sd, st)])
                     for sd in ("P", "C") for st in keys if (sd, st) in stage_rows]
            print("  perf_stage(us): " + " ".join(parts), flush=True)
        # ★ 2026-12-16：把颜色流统计落盘(便于多用例批量统计分析)
        try:
            with open(os.path.join(rdir, "colour_stats.txt"), "w", encoding="utf-8") as f:
                f.write("proto=%s\n" % cproto)
                for line in colp[-3:]:
                    f.write("prod: %s\n" % line)
                for line in colc[-3:]:
                    f.write("cons: %s\n" % line)
                if stage_rows:
                    f.write("stage: %s\n" % " ".join(parts))
        except Exception:
            pass


def run_one(tag, extra, note, duration, warmup, dry):
    rdir = os.path.join(LOGROOT, tag)
    print("==== %s | %s" % (tag, note), flush=True)
    if dry:
        print("  env: %s" % " ".join("%s=%s" % kv for kv in sorted(extra.items())))
        print("  MGPU_LOG_DIR=%s" % rdir)
        return True
    if os.path.isdir(rdir):
        shutil.rmtree(rdir)
    os.makedirs(rdir)

    env = os.environ.copy()
    for k in PURGE:
        env.pop(k, None)
    env.update(BASE_ENV)
    if tag in FG_GATE_TAGS:
        env.update(FG_GATE_ENV)
    if tag in BUS_TAGS:
        env.update(BUS_ENV)
    env.update({k: str(v) for k, v in extra.items()})
    env["MGPU_LOG_DIR"] = rdir
    env["MGPU_HOST_SECS"] = str(int(duration) + 60)
    env["MGPU_GAME_EXE"] = "fr_harness.exe"

    prod_out = open(os.path.join(rdir, "prod_console.log"), "w", encoding="utf-8")
    cons_out = open(os.path.join(rdir, "cons_console.log"), "w", encoding="utf-8")
    p = c = None
    forced = False
    kill_done = False
    try:
        print("  [1/3] 启动 producer(加载数据集，warmup %ds)..." % int(warmup), flush=True)
        p = subprocess.Popen(["cmd", "/c", PROD_BAT, FRAMES], cwd=GAME, env=env,
                             stdout=prod_out, stderr=subprocess.STDOUT)
        t0 = time.time()
        nxt = t0 + 5.0
        while time.time() - t0 < warmup:
            time.sleep(0.5)
            if p.poll() is not None:
                print("  [err] 生产者提前退出 rc=%s(看 prod_console.log)" % p.returncode,
                      flush=True)
                return False
            if time.time() >= nxt:
                nxt = time.time() + 5.0
                print("  ... warmup %ds/%ds" % (int(time.time() - t0), int(warmup)), flush=True)
        print("  [2/3] 启动 consumer(窗口 1980,0 1800x1000)，运行 %ds(Ctrl+C 可提前结束)..." %
              int(duration), flush=True)
        c = subprocess.Popen(["cmd", "/c", CONS_BAT], cwd=GAME, env=env,
                             stdout=cons_out, stderr=subprocess.STDOUT)
        t0 = time.time()
        nxt = t0 + 10.0
        kill_at = t0 + duration * 0.5
        while time.time() - t0 < duration:
            time.sleep(0.5)
            if tag in ("consumer_kill", "ev_worker_kill") and not kill_done and time.time() >= kill_at:
                kill_done = True
                # 只杀 supervisor 拉起的 worker 子进程（不是 supervisor 本身）
                wpid = 0
                cl = os.path.join(rdir, "harness_consumer.log")
                try:
                    with open(cl, "r", encoding="utf-8", errors="replace") as f:
                        txt = f.read()
                    ms = re.findall(r"\[supervisor\] spawn worker epoch=\d+ pid=(\d+)", txt)
                    if tag == "ev_worker_kill":
                        ms = re.findall(r"\[sup\] spawn sid=\d+ pid=(\d+)", txt)
                    if ms:
                        wpid = int(ms[-1])
                except OSError:
                    pass
                if wpid > 0:
                    run(["taskkill", "/F", "/PID", str(wpid)])
                    print("  [action] %s -> taskkill /F /PID %d (t=%.1fs)" % (
                        tag, wpid, time.time() - t0), flush=True)
                    try:
                        with open(os.path.join(rdir, "consumer_kill.txt"), "w",
                                  encoding="utf-8") as f:
                            f.write("killed_pid=%d at_s=%.2f\n" % (wpid, time.time() - t0))
                    except OSError:
                        pass
                else:
                    print("  [warn] consumer_kill: 未在日志找到 spawn worker pid", flush=True)
            if time.time() >= nxt:
                nxt = time.time() + 10.0
                print("  ... running %ds/%ds  prod=%s cons=%s" % (
                    int(time.time() - t0), int(duration),
                    "on" if p.poll() is None else "EXIT",
                    "on" if c.poll() is None else "EXIT"), flush=True)
        print("  [3/3] 停止 ...", flush=True)
        forced = not stop_graceful("mgpu_vrr_host.exe")
        time.sleep(2.0)
        kill("fr_harness.exe", force=True)
    except KeyboardInterrupt:
        print("  [interrupt] Ctrl+C -> 停止 producer/consumer", flush=True)
        kill("mgpu_vrr_host.exe", force=True)
        kill("fr_harness.exe", force=True)
        forced = True
    finally:
        for f in (prod_out, cons_out):
            try:
                f.close()
            except OSError:
                pass
        for pr in (c, p):
            if pr is not None:
                try:
                    pr.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    pass

    with open(os.path.join(rdir, "run_meta.txt"), "w", encoding="utf-8") as f:
        f.write("tag=%s\nduration_s=%s\nnote=%s\nenv=%s\nforced=%s\n" % (
            tag, duration, note,
            " ".join("%s=%s" % kv for kv in sorted(extra.items())), int(forced)))

    need = ["perf_producer.csv", "perf_consumer.csv",
            "xess_mfg_producer.log", "harness_consumer.log"]
    missing = [n for n in need if not os.path.isfile(os.path.join(rdir, n))]
    if missing:
        print("  [warn] 缺文件：%s" % ", ".join(missing), flush=True)
    if forced:
        print("  [warn] 消费者未优雅退出", flush=True)
    marker_on = str(extra.get("MGPU_MARKER_READ", "0")) == "1"
    if tag in FG_GATE_TAGS or tag in BUS_TAGS:
        marker_on = True
    summarize_run(rdir, marker_on)
    judge_ok = True
    if tag in FG_GATE_TAGS:
        if os.path.isfile(VERIFY_GATE):
            print("  -- gate verdict --", flush=True)
            r = run([sys.executable, VERIFY_GATE, "--dir", rdir, "--tag", tag])
            vout = (r.stdout or "") + (r.stderr or "")
            print(vout, flush=True)
            try:
                with open(os.path.join(rdir, "judge.txt"), "w", encoding="utf-8") as f:
                    f.write(vout)
            except OSError:
                pass
            judge_ok = (r.returncode == 0)
        else:
            print("  [warn] 缺判定脚本：%s" % VERIFY_GATE, flush=True)
            judge_ok = False
    elif tag in BUS_TAGS:
        if os.path.isfile(VERIFY_EVENTS):
            print("  -- bus events verdict --", flush=True)
            r = run([sys.executable, VERIFY_EVENTS, "--dir", rdir, "--tag", tag])
            vout = (r.stdout or "") + (r.stderr or "")
            print(vout, flush=True)
            try:
                with open(os.path.join(rdir, "judge.txt"), "w", encoding="utf-8") as f:
                    f.write(vout)
            except OSError:
                pass
            judge_ok = (r.returncode == 0)
        else:
            print("  [warn] 缺判定脚本：%s" % VERIFY_EVENTS, flush=True)
            judge_ok = False
    print("  -> %s" % rdir, flush=True)
    return (not missing) and judge_ok


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--duration", type=float, default=44.0)
    ap.add_argument("--warmup", type=float, default=4.0)
    ap.add_argument("--only", default="")
    ap.add_argument("--dry-run", action="store_true")
    a = ap.parse_args()

    if not os.path.isfile(PROD_BAT) or not os.path.isfile(CONS_BAT):
        print("[err] 缺底座 bat：%s / %s" % (PROD_BAT, CONS_BAT))
        return 2
    if proc_running("Cyberpunk2077.exe"):
        print("[err] Cyberpunk2077.exe 正在运行：场景必须在复现台(fr_harness)跑")
        return 2
    if proc_running("mgpu_vrr_host.exe") or proc_running("fr_harness.exe"):
        kill("mgpu_vrr_host.exe", force=True)
        kill("fr_harness.exe", force=True)
        time.sleep(1)

    only = {s.strip() for s in a.only.split(",") if s.strip()}
    ok = True
    try:
        for tag, extra, note in SCENARIOS:
            if only and tag not in only:
                continue
            dur = a.duration
            if dur == 44.0 and tag in TAG_DURATION:
                dur = TAG_DURATION[tag]
            ok = run_one(tag, extra, note, dur, a.warmup, a.dry_run) and ok
    except KeyboardInterrupt:
        kill("mgpu_vrr_host.exe", force=True)
        kill("fr_harness.exe", force=True)
        print("\n[interrupt] 已停止(日志根：%s)" % LOGROOT, flush=True)
        return 130
    print("\n完成。日志根：%s" % LOGROOT)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
