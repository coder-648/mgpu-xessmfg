#!/usr/bin/env python3
"""R55（--df-beat）的算术自检：每批张数的 Bresenham 分配。

为什么需要：固定刷新面板上"输出 = 面板刷新率且零重复帧"完全取决于这个分配器。
它必须满足三条性质，任何一条破掉都会让画面比现在更差：

  1. **均值收敛**：Σ张数 × vblank == Σ输入间隔（所以平均输出 = 面板刷新率）。
     输入 3.06 vblank/批 -> 100 批应出 306 张（不是 300，也不是 400）。
  2. **只有两个值**：序列只出现 floor 和 ceil（3 和 4），不会出现 2 或 5；
     相邻的 4 之间间隔均匀（Bresenham 的性质），不是"攒够了连续来两个"。
  3. **夹紧不欠账**：触到 kmin/kmax 时余额清零，债务不会累积到后面爆发
     （x4 @25 fps 需要 5x、库不支持 -> 必须老实退回 4 张，而不是记 0.8 的账）。

把 C++ 里的 `df_beat_pick` 原文抽出来编译，与这里的 Python 复述逐例对照；
没有 g++ 时跳过编译部分（不算失败）。
"""
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
SRC020 = os.path.join(ROOT, "dynamic_frame", "modules", "020_state_overlay.inc")
s020 = open(SRC020, encoding="utf-8", errors="ignore").read()
SRC010 = os.path.join(ROOT, "dynamic_frame", "modules", "010_platform.inc")
s010 = open(SRC010, encoding="utf-8", errors="ignore").read()
SRCPROD = os.path.join(ROOT, "dynamic_frame", "producer", "producer.cpp")
sprod = open(SRCPROD, encoding="utf-8", errors="ignore").read()
SRC030 = os.path.join(ROOT, "dynamic_frame", "modules", "030_devices_capture_fg.inc")
s030 = open(SRC030, encoding="utf-8", errors="ignore").read()
SRC040 = os.path.join(ROOT, "dynamic_frame", "modules", "040_cadence.inc")
SRC160 = os.path.join(ROOT, "dynamic_frame", "modules", "160_main.inc")
SRC140 = os.path.join(ROOT, "dynamic_frame", "modules", "140_frame.inc")

checks = 0
fails = 0


def check(cond, msg):
    global checks, fails
    checks += 1
    if not cond:
        fails += 1
    print("[ %s ] %s" % ("ok" if cond else "FAIL", msg))
    return cond


def beat_pick(acc, t_in_ms, vblank_ms, kmin, kmax):
    if vblank_ms <= 0.1 or t_in_ms <= 0.1 or t_in_ms > 1000.0:
        return 0.0, kmin
    if kmax < kmin:
        kmax = kmin
    v = (t_in_ms / vblank_ms) + acc
    n = int(v)                      # floor
    if n < kmin:
        n, acc = kmin, 0.0
    elif n > kmax:
        n, acc = kmax, 0.0
    else:
        acc = v - n
    if acc < 0.0:
        acc = 0.0
    if acc >= 1.0:
        acc = 0.999
    return acc, n


def run(nbatches, t_in_ms, vblank_ms, kmin, kmax):
    acc = 0.0
    out = []
    for _ in range(nbatches):
        acc, n = beat_pick(acc, t_in_ms, vblank_ms, kmin, kmax)
        out.append(n)
    return out


VB = 1000.0 / 120.0        # 8.3333 ms

print("== A. 源码里是这套机制（防止文档/代码脱节） ==")
s040 = open(SRC040, encoding="utf-8", errors="ignore").read()
s160 = open(SRC160, encoding="utf-8", errors="ignore").read()
s140 = open(SRC140, encoding="utf-8", errors="ignore").read()
SRC100 = os.path.join(ROOT, "dynamic_frame", "modules", "100_convert_warp.inc")
s100 = open(SRC100, encoding="utf-8", errors="ignore").read()
SRC130 = os.path.join(ROOT, "dynamic_frame", "modules", "130_input_cache.inc")
s130 = open(SRC130, encoding="utf-8", errors="ignore").read()
check("static inline UINT df_beat_pick(" in s040, "df_beat_pick 在 040（纯函数，可离线编译）")
check("g_df_beat_acc" in s040 and "g_df_beat" in s040, "beat 状态在 040")
check('L"--df-beat"' in s160 and "bm[9] != L'-'" in s160,
      "开关在 160，且不会误匹配 --df-beat-max")
check("beat_period_ms = static_cast<double>(n) * vb;" in s160,
      "tick 周期 = 本批张数 x vblank（否则幅度/相位对不上）")
check("const double slot = (beat_period_ms > 0.5) ? beat_period_ms" in s160,
      "slot 走 beat 的周期")
check("if (g_df_beat && g_df_beat_kmin >= 1) { cur = g_df_beat_kmin; }" in s160,
      "控制器的 k 用基准档（否则 content 随 3/4 交替抖 ±33%）")
check("if (!g_df_beat) { fg_set_interp(k - 1," in s160,
      "beat 开启时不再让 c-target 抢 interp")
check('j.Int("K_hold_frames"' in s140 and 'j.Num("K_frozen_ms"' in s140,
      "平滑度的直接度量（重复帧数 / 冻结毫秒）在 140")
# v0.1.59（R56）：真机 86 抓到两个 bug。
check("g_ctl->df_k >= 2" in s160 and "? static_cast<UINT>(g_ctl->df_k)" in s160,
      "kmin 取控制器决定的 k（真机 86：取 g_fg_interp_actual 会棘轮，36 fps 也回不到 3）")
check("df beat warm-up" in s160 and "g_df_beat_warmed" in s160,
      "一次性预热（第一次切到某档 16.4 ms、启动时切 2 只要 5 us，必须分开量）")
# v0.1.62（R59）：VRR 的 pacing 公式与 Present 同步间隔
check("p = 1000.0 / f_in_hz;" in s040 and "p < k * vmin" in s040 and "p > k * vmax" in s040,
      "VRR 周期 = 1000/f_in（一批=一个输入间隔），窗口按单帧周期 p/k 夹取")
check("1000.0 / (k * f_in_hz)" not in s040,
      "旧的 1000/(k*f_in) 已删除（它会 3 倍超供）")
check("g_df_present_sync()" in s100 and "g_df_present_sync()" in s140,
      "Present 走 g_df_present_sync()（vrr 用 SyncInterval 1）")
check("g_df_pace_mode == 1 && !g_tearing" in s040,
      "ALLOW_TEARING 与 SyncInterval 1 互斥（DXGI 规定）")
# v0.1.64（R61）：VRR 与固定刷新的处理必须**明确隔离**，而且只能有一处。
# 真机 88（0.1.62）就是把这唯一一处写进了 paced 路径（g_pace_ms=0，永不执行）
# -> K_vrr_skips=0、K_hold_frames 48/s。
check(s160.count("++g_df_vrr_skips;") == 1,
      'VRR 的 skip-present 只有一处（实际 %d 处）' % s160.count('++g_df_vrr_skips;'))
i_skip = s160.find("++g_df_vrr_skips;")
i_main = s160.find("if (!g_df_ready.empty()) {")
check(0 < i_skip < i_main, "它在**主路径**里（在 ready 分支之前，paced 路径之前不算）")
check("(g_df_pace_mode == 1) ? 0.0 : g_df_pace_period_ms" in s160,
      "VRR 的 slot = 0（arrival-driven，含 1X），固定刷新用 g_df_pace_period_ms")
check("g_df_tick_late_ms = (g_df_pace_mode == 1)" in s160,
      "vblank 迟到契约只在 fixed 下统计（VRR 的 next_tick 就是上一帧完成时刻）")
# v0.1.59（R56）：实测平均张数只用于**上报**，不能再进 k 的回路。
check('j.Num("K_beat_n_avg"' in s140 and "frames_per_batch" not in s160,
      'n-bar 只上报；content 不读 n-bar（否则 k 与 beat 又会打结）')
check("k pinned to %u (round(C/f_cap)" in s160,
      "beat 下 k = round(C/f_cap)（35-40 输入 -> k=3，不退到 30x4）")
check("if (g_df_supervisor == 1 && !g_df_beat && !g_df_k_pin) {" in s160 and
      "} else if (f_cap > 1.0 && !g_df_beat && !g_df_k_pin) {" in s160,
      "beat/k-pin 开启时两个 k 控制器都停 -> 双向耦合被切断（单向：k 只当 beat 的下限）")
check('L"--df-k-pin"' in s160 and "g_df_k_pin = true;" in s160,
      "--df-k-pin 在源码里（非 VRR 的输入优先 k 策略）")
check('g_df_k_pin = true;' in s160 and 'k now uses --df-k-pin' in s160,
      'beat 自动关闭时退回到 k-pin（而不是让 AIMD 把 k 推到 4）')
check("a steady-state switch cost %u us" in s160,
      "稳态切换 > 2 ms 自动放弃 beat（回到固定张数，不再抖）")


print("== B. 均值收敛：Σ张数 x vblank == Σ输入间隔 ==")
# 真机 81 实测：k=3、120 Hz、输入 39.2 fps = 25.51 ms = 3.061 vblank
SEQ = run(100, 25.51, VB, 3, 4)
check(sum(SEQ) == 306, "3.061 vblank/批 x 100 批 -> 306 张（实际 %d）" % sum(SEQ))
check(abs(sum(SEQ) * VB - 100 * 25.51) < VB, "总时长与 100 个输入间隔差 < 1 vblank")
check(set(SEQ) == {3, 4}, "只有 3 和 4（实际 %s）" % sorted(set(SEQ)))
idx = [i for i, n in enumerate(SEQ) if n == 4]
gaps = [b - a for a, b in zip(idx, idx[1:])]
check(len(set(gaps)) <= 2 and min(gaps) >= 16,
      "4 张的批间隔均匀（%s），不是攒够了连续爆发" % sorted(set(gaps)))

SEQ2 = run(100, 1000.0 / 55.0, VB, 2, 3)
check(set(SEQ2) == {2, 3}, "x2@55fps 只有 2/3（%s）" % sorted(set(SEQ2)))
check(abs(sum(SEQ2) * VB - 100 * (1000.0 / 55.0)) < VB, "x2@55fps 总时长对齐")

print("== C. 夹紧不欠账（x4 @25 fps 是物理天花板，不是 bug） ==")
SEQ3 = run(50, 40.0, VB, 4, 4)
check(set(SEQ3) == {4}, "上限 4x 时全部出 4 张（%s）" % sorted(set(SEQ3)))
check(sum(SEQ3) == 200, "50 批 x 4 = 200 张，债务没有累积成 5")
SEQ4 = run(50, 15.0, VB, 3, 4)
check(set(SEQ4) == {3}, "比 kmin 还快时全部出 3 张（%s）" % sorted(set(SEQ4)))
SEQ5 = run(30, 8.0, VB, 1, 4)
check(set(SEQ5) == {1}, "kmin=1 时不会返回 0（%s）" % sorted(set(SEQ5)))

print("== D. 非法输入不产生假数据 ==")
for t in (0.0, -5.0, 1500.0):
    acc, n = beat_pick(0.4, t, VB, 3, 4)
    check(n == 3 and acc == 0.0, "t_in=%.1f -> kmin 且余额清零" % t)
acc, n = beat_pick(0.4, 25.0, 0.0, 3, 4)
check(n == 3 and acc == 0.0, "vblank=0 -> kmin 且余额清零")
acc = 0.0
for _ in range(500):
    acc, _n = beat_pick(acc, 25.51, VB, 3, 4)
    if not (0.0 <= acc < 1.0):
        break
check(0.0 <= acc < 1.0, "余额永远在 [0,1)（500 批后 %.3f）" % acc)

CXX = shutil.which("g++") or shutil.which("c++") or shutil.which("clang++")
if CXX is None:
    print("\n[skip] 没有 g++/c++/clang++ —— 跳过源码编译对照（不算失败）")
else:
    print("\n== E. 把 C++ 的 df_beat_pick 原文抽出来编译，逐例对照 ==")
    src = open(SRC040, encoding="utf-8", errors="ignore").read()
    start = src.index("static inline UINT df_beat_pick(")
    open_idx = src.index("{", start)
    depth = 0
    end = None
    for i in range(open_idx, len(src)):
        if src[i] == "{":
            depth += 1
        elif src[i] == "}":
            depth -= 1
            if depth == 0:
                end = i + 1
                break
    fn = src[start:end]
    cases = [(25.51, VB, 3, 4), (20.0, VB, 2, 3), (40.0, VB, 4, 4),
             (15.0, VB, 3, 4), (8.0, VB, 1, 4), (0.0, VB, 3, 4),
             (25.0, 0.0, 3, 4), (33.4, VB, 4, 4)]
    probe = """
#include <cstdio>
typedef unsigned int UINT;
%s
int main() {
    const double cases[][4] = {
%s
    };
    for (unsigned c = 0; c < sizeof(cases)/sizeof(cases[0]); ++c) {
        double acc = 0.0;
        unsigned sum = 0, lo = 99, hi = 0;
        for (int i = 0; i < 100; ++i) {
            UINT n = df_beat_pick(&acc, cases[c][0], cases[c][1],
                                  (UINT)cases[c][2], (UINT)cases[c][3]);
            sum += n; if (n < lo) lo = n; if (n > hi) hi = n;
        }
        printf("%%u %%u %%u %%.3f\\n", sum, lo, hi, acc);
    }
    return 0;
}
""" % (fn, ",\n".join("        {%.17g, %.17g, %.1f, %.1f}" % t for t in cases))
    with tempfile.TemporaryDirectory() as td:
        srcf = os.path.join(td, "beat.cpp")
        exe = os.path.join(td, "beat.exe" if os.name == "nt" else "beat.out")
        open(srcf, "w", encoding="utf-8").write(probe)
        r = subprocess.run([CXX, "-O0", "-std=c++17", srcf, "-o", exe],
                           capture_output=True, text=True)
        if r.returncode != 0:
            check(False, "源码块编译失败：%s" % (r.stderr.strip().splitlines()[-3:] or ""))
        else:
            out = subprocess.run([exe], capture_output=True, text=True).stdout.split("\n")
            got = [l.split() for l in out if l.strip()]
            check(len(got) == len(cases), "C++ 跑了 %d 个用例" % len(cases))
            for (t_in, vb, kmin, kmax), g in zip(cases, got):
                seq = run(100, t_in, vb, int(kmin), int(kmax))
                want = "%d %d %d" % (sum(seq), min(seq), max(seq))
                check(" ".join(g[:3]) == want,
                      "t_in=%.2f vb=%.2f k=[%d,%d]: C++ %s == py %s"
                      % (t_in, vb, kmin, kmax, " ".join(g[:3]), want))

print("== F. v0.1.66（R63）：基线默认 = VRR + k-pin（实测形态就是默认值） ==")
# 真机 88 的达标形态原来要 4 个显式参数（--df-k-pin --df-pace=vrr --df-vrr-min=120
# --df-vrr-max=48）。如果默认值还是 fixed / k-pin=off，那么"部署完就能用"是假的：
# 每组都要复制参数，漏一个就退回 0.1.59 之前的行为。
check("static int    g_df_pace_mode    = 1;" in s040,
      "040: pace 默认 = vrr（基线）")
check("static bool      g_df_k_pin = true;" in s040,
      "040: k-pin 默认 = ON（基线）")
check("static double g_df_vrr_min_ms   = 0.0;" in s040 and
      "static UINT      g_df_k_max = 0;" in s040,
      "040: vmin 是 auto 哨兵、k-max 默认 0（= 提供方上限）")
check("if (vmin <= 0.0) { vmin = refresh_ms_; }" in s040 and
      "if (vmax <= 0.0) { vmax = 1000.0 / 48.0; }" in s040,
      "040: df_pace_period 自己解析 auto 窗口（纯函数，120/240 Hz 自适应）")
check('L"--df-pace=fixed"' in s160 and
      "g_df_pace_mode = 0; g_df_k_pin = false;" in s160,
      "160: --df-pace=fixed 显式退回固定刷新，并把 k 交回控制器")
check("kp[10] == L'=' && kp[11] == L'0'" in s160 and 'L"--df-no-k-pin"' in s160,
      "160: --df-k-pin=0 / --df-no-k-pin 是 k-pin 的显式退出口")
check("supervisor_explicit" in s160,
      "160: 显式 --df-supervisor=... 时不让 k-pin 短路控制器（历史脚本可复现）")
check('L"--df-k-max="' in s160 and "if (g_df_k_max >= 2 && kc > g_df_k_max)" in s160,
      "160: --df-k-max=N 硬上限在 k 的 pin 点生效（P2：低输入不再 pin 到 4）")
check("if (g_df_beat && g_df_pace_mode == 1)" in s160 and
      "pace forced to fixed" in s160,
      "160: --df-beat 自动把 pace 按回 fixed（不变量 3：两种机制不混用）")
check("if (!g_df_presenter || g_fg_colour_shared)" in s160,
      "160: 默认 VRR 只作用于 DF presenter；普通 Present 仍是 SyncInterval 0")
check("p_fixed > p_vrr" in s160 and "last_wcs" in s160,
      "160: 开关按命令行最后一次出现生效（DF_EXTRA 能覆盖脚本里的显式参数）")
check('j.Int("K_k_pin"' in s140 and 'j.Int("K_k_max"' in s140 and
      'j.Num("K_vrr_min_hz"' in s140 and 'j.Num("K_vrr_max_hz"' in s140,
      "140: 默认值本身进入 metrics（df_89 可与 df_88 逐列对比）")
check(s160.count("++g_df_vrr_skips;") == 1,
      "VRR 的 skip-present 仍然只有一处（默认切换没有复制这段逻辑）")
print("== I. v0.1.68（R65）：consumer 侧 FG 门控（producer 停发 -> 1X 上屏） ==")
check("g_df_gate_off" in s040 and "g_df_gate_enters" in s040 and
      "g_df_gate_frames" in s040, "040: gate 状态/计数在")
check("if (lp.duplicate && !g_df_1x_mode)" in s140,
      "140: gate off 时不再丢弃重复帧")
check("if (g_df_1x_mode) {" in s140 and "g_lock_no_slot_streak = 9" in s140,
      "140: gate off 跳过 pair-miss 的 hold/8 帧惩罚，直接 1X")
check("!g_df_1x_mode && (g_pair_degraded || of_ready_fallback)" in s140,
      "140: gate off 不允许 degraded 复用旧 slot")
check("if (r.lp.duplicate && !g_df_1x_mode)" in s160,
      "160: gate off 时把重复帧放进 ready（1X 上屏）")
check("1X passthrough" in s160 and "df FSM %s -> %s" in s160,
      "160: 状态切换有日志（含 1X/FG on 与 60 Hz clamp）")
check('j.Int("K_fg_gate"' in s140 and 'j.Int("K_gate_frames"' in s140 and
      'j.Int("K_gate_enters"' in s140, "140: gate 指标")
check("g_df_layout_changes" in s040 and "++g_df_layout_changes" in s130,
      "R65: render 尺寸变化计数（黑闪排查）")
check("out_per_batch = g_df_1x_mode ? 1.0" in s160,
      "R65: gate off 时 distinct 按每 WGC 帧 1 输出计算（不再乘 k）")
check('j.Int("K_layout_changes"' in s140 and 'j.Int("K_producer_gen"' in s140 and
      'j.Num("K_producer_render_w"' in s140, "140: layout/render 尺寸指标")
print("== J. v0.1.69（R66）：gate off 的 VRR 地板（OLED 低帧率闪烁） ==")
check("g_df_vrr_floor_hz" in s040 and "g_df_vrr_floor_ms" in s040 and
      "g_df_floor_frames" in s040, "040: 地板状态在")
check('L"--df-vrr-floor="' in s160 and "floor_due" in s160,
      "160: --df-vrr-floor= 与 floor_due 在")
check("df_wait_until_ms(g_df_last_present_ms + g_df_vrr_floor_ms)" in s160,
      "160: 地板用精确等待（Sleep(8) 会把 60 Hz 量化成 40–60）")
check('j.Int("K_floor_frames"' in s140 and 'j.Num("K_vrr_floor_hz"' in s140,
      "140: 地板上屏次数/频率进入 metrics")
print("== K. v0.1.78（R75）：取消 CPU 高压（loading safe）检测 ==")
# 判定“渲染卡还能不能生成”的地方只有渲染卡的 FG 门控一处；加载/菜单由 fakerFG 自己
# 反应（DLSS-G off -> producer 停发 / fg_enabled=0 -> OFF）。之前用系统 CPU 去猜、
# 再从消费卡反控，是 1X 链路还不完整时的兜底。
check("g_df_loading_safe" not in s040 and "df_sample_sys_cpu" not in s040 and
      "g_df_sys_cpu_pct" not in s040,
      "040: 系统 CPU 采样 / loading safe 已删除")
check("kDfFgSuspend" not in s040 and "kDfFgSuspend" not in s160,
      "040/160: 状态机里没有 SUSPEND（CPU 高压不再是一个状态）")
check("retired (0.1.78)" in s160 and 'L"--df-loading-60"' in s160 and
      'L"--df-loading-cpu="' in s160,
      "160: 旧开关仍被识别，只打一行 retired（历史脚本不用改）")
check("g_df_loading_safe" not in s160 and "g_df_safe_frames" not in s160,
      "160: 消费卡不再采样 CPU / 不再有 loading 帧计数")
check('j.Num("K_sys_cpu_pct"' not in s140 and 'j.Int("K_loading_safe"' not in s140 and
      'j.Int("K_safe_frames"' not in s140,
      "140: loading 指标已删除（K_fg_state 是唯一的时间线）")
check("if (lp.duplicate && !g_df_1x_mode)" in s140 and
      "if (g_df_1x_mode) {" in s140 and
      "!g_reuse_frame && colour11 != nullptr && g_ctl != nullptr && !g_df_1x_mode" in s140,
      "140: 1X 模式跳过配对/重复丢弃/旧 slot 回退")
check("static bool fg_set_enabled" in s030 and
      'fg_set_enabled(true, "FSM RUN")' in s160 and
      '"FSM OFF"' in s160 and '"FSM FAULT"' in s160,
      "R68/R73: 1X 各状态 SetEnabled(0)，只有 RUN 才 SetEnabled(1)（避免 XeFG 分配）")
check("if (g_df_1x_mode) { return; }" in s030,
      "R68: 1X 期间 fg_set_interp 直接拒绝（不重初始化 XeFG）")
check("if (g_df_1x_mode) { return; }   // v0.1.71：1X 门控优先于 dyn-mfg" in s040,
      "R68: 1X 期间 dyn-mfg 不动 SetEnabled")
check("if (!g_df_1x_mode) { prefetch_publications(); }" in s160 and
      "prefetch_next_inputs(g_mv_slot % slots);" in s140 and
      "!g_prefetch_inputs && !g_pf_pub" not in s140,
      "R68: 1X 跳过 producer 预取/跨卡拷贝")
check("if (g_df_1x_mode && g_ctl != nullptr)" in s140 and
      "g_ctl->request_mask = 0;" in s140,
      "R68: 1X 时请求掩码清零（producer 不再拷 MV/depth/colour）")
check("g_upsample && pf_hit && !g_df_1x_mode" in s140,
      "R68: 1X 跳过 upsample 重建")
g_fg_interp_force = ("g_fg_interp_force = true;" in s160 and
                     'fg_set_interp(static_cast<UINT>(k - 1), "FSM RUN")' in s160)
check(g_fg_interp_force, "R68: 进入 RUN 强制恢复当前 interp（SetEnabled(1) 后）")
check("static bool g_df_1x_mode = true;" in s020,
      "R68: g_df_1x_mode 在 020（030 的 fg_set_interp 可见）")
check("if (g_xell && !g_reuse_frame && !g_df_1x_mode)" in s140,
      "R69: 1X 跳过 XeLL 的 marker/sleep")
check("const double silent_ms" in s160 and
      "? (gate_now_ms - s_last_pub_ms) : 1.0e9" in s160,
      "R70/R73: 首个 publication 之前 silent_ms=1e9 -> OFF（不让 XeFG 先 Present）")
check("SetEnabled(0) at init (deferred" in s040 and "g_df_fg_enabled = false;" in s040,
      "R71: init 先 SetEnabled(0)，首次 publication 后才启用 XeFG")
print("== L. v0.1.76（R73）：FG 链路显式状态机（OFF/ARMED/RUN/SUSPEND/FAULT） ==")
# 目标只有一条：**producer 侧被 fakerFG 门控中止 FG 时，整条链路走 1X 通道** ——
# 必要环节（WGC 捕获 / 真实颜色上屏 / Present / credit drain / 地板节拍）继续，
# 不必要环节（XeFG SetEnabled / tag / interp / 预取 / 拷贝 / upsample / XeLL / 配对）关闭。
check("static inline DfFgOut df_fg_fsm(int state, const DfFgIn& in)" in s040,
      "040: 状态步进是纯函数（可离线编译）")
check("kDfFgOff" in s040 and "kDfFgArmed" in s040 and "kDfFgRun" in s040 and
      "kDfFgFault" in s040 and "kDfFgSuspend" not in s040,
      "040: 四个状态（OFF/ARMED/RUN/FAULT；SUSPEND 已随 CPU 检测一起删除）")
check("static int       g_df_fg_state = kDfFgOff;" in s040 and
      "static bool      g_df_pair_work = false;" in s040 and
      "g_df_fg_flag_valid" in s040 and
      "g_df_fault" in s040,
      "040: 状态 / 配对开关 / 门控真源 / 故障标志")
check("const DfFgOut fo = df_fg_fsm(g_df_fg_state, fin);" in s160 and
      "g_df_1x_mode = fo.onex;" in s160 and
      "g_df_pair_work = fo.pair_work;" in s160,
      "160: 每拍一次步进，1x/pair_work 由状态派生（不再各拼表达式）")
check("if (g_df_pair_work && g_ctl != nullptr)" in s160 and
      "g_df_pair_ready = (g_df_pair_verified_run >= g_df_pair_run_need);" in s160,
      "160: 只有 ARMED/RUN 做配对；进 RUN 需要连续 verified pair")
check("if (g_df_pair_work && !g_reuse_frame && colour11 != nullptr" in s140,
      "140: OFF/SUSPEND 完全跳过 marker 配对（菜单下不再解码）")
check("pres_ms >= g_df_fault_present_ms" in s140 and "g_df_fault = true;" in s140,
      "140: RUN 里 Present 超时 -> FAULT（XeFG 分配失败的唯一可靠观测）")
check("const bool mv_available = !g_df_1x_mode && pair_ok && g_ctl &&" in s140,
      "140: 1X 连复用帧都不打 tag（pair_ok = g_reuse_frame 的漏洞）")
check('L"--df-pair-run="' in s160 and 'L"--df-pair-drop="' in s160 and
      'L"--df-fault-retry"' in s160 and 'L"--df-fault-present-ms="' in s160,
      "160: 状态机参数都有开关（默认值 = 基线）")
check('j.Int("K_fg_state"' in s140 and 'j.Int("K_pair_work"' in s140 and
      'j.Int("K_fg_flag_valid"' in s140 and 'j.Int("K_fault_enters"' in s140,
      "140: 状态 / 配对开关 / 门控真源 / 故障次数进入 metrics")
check('fg_set_enabled(true, "legacy present path (no FSM)")' in s160 and
      "g_df_fg_state  = kDfFgRun;" in s160,
      "160: 非 presenter 路径不跑 FSM，初始化后立刻恢复 XeFG（run_*.bat 不会永久 1X）")


FG_OFF, FG_ARMED, FG_RUN, FG_FAULT = 0, 1, 2, 3


def fg_fsm(state, pub_alive, pub_fresh, fault, force_off, retry,
           rearm_ok, pair_run, miss_run, need, drop):
    need = need if need >= 1 else 1
    drop = drop if drop >= 1 else 1
    pub_ok = bool(pub_alive and pub_fresh)
    if state == FG_FAULT:
        nxt = FG_ARMED if (retry and rearm_ok and pub_ok and pair_run >= need) else FG_FAULT
    elif fault:
        nxt = FG_FAULT
    elif force_off:
        nxt = FG_OFF
    elif not pub_ok:
        nxt = FG_OFF
    elif state == FG_RUN:
        nxt = FG_ARMED if miss_run >= drop else FG_RUN
    else:
        nxt = FG_RUN if pair_run >= need else FG_ARMED
    return (nxt,
            int(nxt != FG_RUN),
            int(nxt in (FG_RUN, FG_ARMED) or (nxt == FG_FAULT and retry)),
            int(nxt == FG_RUN))


# (state, pub_alive, pub_fresh, fault, force_off, retry, rearm_ok,
#  pair_run, miss_run, need, drop) -> (state, 1x, pair_work, xefg_on)
FSM_CASES = [
    ((FG_OFF, 0, 0, 0, 0, 0, 0, 0, 0, 2, 30), (FG_OFF, 1, 0, 0)),
    ((FG_OFF, 1, 1, 0, 0, 0, 0, 0, 0, 2, 30), (FG_ARMED, 1, 1, 0)),
    ((FG_ARMED, 1, 1, 0, 0, 0, 0, 1, 0, 2, 30), (FG_ARMED, 1, 1, 0)),
    ((FG_ARMED, 1, 1, 0, 0, 0, 0, 2, 0, 2, 30), (FG_RUN, 0, 1, 1)),
    ((FG_RUN, 1, 1, 0, 0, 0, 0, 2, 5, 2, 30), (FG_RUN, 0, 1, 1)),
    ((FG_RUN, 1, 1, 0, 0, 0, 0, 0, 30, 2, 30), (FG_ARMED, 1, 1, 0)),
    ((FG_RUN, 1, 0, 0, 0, 0, 0, 0, 0, 2, 30), (FG_OFF, 1, 0, 0)),
    ((FG_RUN, 1, 1, 1, 0, 0, 0, 2, 0, 2, 30), (FG_FAULT, 1, 0, 0)),
    ((FG_FAULT, 1, 1, 1, 0, 0, 1, 2, 0, 2, 30), (FG_FAULT, 1, 0, 0)),
    ((FG_FAULT, 1, 1, 0, 0, 1, 1, 2, 0, 2, 30), (FG_ARMED, 1, 1, 0)),
    ((FG_FAULT, 1, 1, 0, 0, 1, 1, 1, 0, 2, 30), (FG_FAULT, 1, 1, 0)),
    ((FG_RUN, 1, 1, 0, 1, 0, 0, 2, 0, 2, 30), (FG_OFF, 1, 0, 0)),
    ((FG_ARMED, 1, 1, 0, 0, 0, 0, 1, 0, 0, 0), (FG_RUN, 0, 1, 1)),
]
for args, want in FSM_CASES:
    got = fg_fsm(*args)
    check(got == want, "fg_fsm(%s) -> %s（期望 %s）" % (args, got, want))

if CXX is not None:
    start = s040.index("enum DfFgState {")
    fn_at = s040.index("static inline DfFgOut df_fg_fsm(", start)
    open_idx = s040.index("{", fn_at)
    depth = 0
    end = None
    for i in range(open_idx, len(s040)):
        if s040[i] == "{":
            depth += 1
        elif s040[i] == "}":
            depth -= 1
            if depth == 0:
                end = i + 1
                break
    fn = s040[start:end]
    probe = """
#include <cstdio>
struct C { int st; bool pa, pf, ft, fo, rt, ra; int pr, mr, need, drop; };
%s
int main() {
    const C cases[] = {
%s
    };
    for (unsigned i = 0; i < sizeof(cases)/sizeof(cases[0]); ++i) {
        const C& c = cases[i];
        DfFgIn in{};
        in.pub_alive = c.pa; in.pub_fresh = c.pf;
        in.fault = c.ft; in.force_off = c.fo; in.retry = c.rt; in.rearm_ok = c.ra;
        in.pair_run = c.pr; in.miss_run = c.mr;
        in.pair_run_need = c.need; in.miss_drop = c.drop;
        DfFgOut o = df_fg_fsm(c.st, in);
        printf("%%d %%d %%d %%d\\n", o.state, (int)o.onex, (int)o.pair_work,
               (int)o.xefg_on);
    }
    return 0;
}
""" % (fn, ",\n".join(
        "        {%d, %d, %d, %d, %d, %d, %d, %d, %d, %d, %d}" % a
        for a, _ in FSM_CASES))
    with tempfile.TemporaryDirectory() as td:
        srcf = os.path.join(td, "fgfsm.cpp")
        exe = os.path.join(td, "fgfsm.exe" if os.name == "nt" else "fgfsm.out")
        open(srcf, "w", encoding="utf-8").write(probe)
        r = subprocess.run([CXX, "-O0", "-std=c++17", srcf, "-o", exe],
                           capture_output=True, text=True)
        if r.returncode != 0:
            check(False, "df_fg_fsm 编译失败：%s"
                  % (r.stderr.strip().splitlines()[-3:] or ""))
        else:
            lines = subprocess.run([exe], capture_output=True, text=True).stdout.split("\n")
            got = [tuple(int(x) for x in ln.split()) for ln in lines if ln.strip()]
            check(got == [w for _, w in FSM_CASES],
                  "C++ df_fg_fsm 与 Python 逐例一致（%d 例）" % len(FSM_CASES))


print("== M. v0.1.77（R74）：门控真源 = 游戏侧 fg_enabled + 1X 的 HDR/marker 路径 ==")
# 需求：直接用游戏的 DLSS-G 开关（显式广播）控制 1X，而不是靠“停发 200 ms”推断；
# 1X 里照样走完转换 pass（HDR 编码 + 四角时空码回填），画面不能冒出白点。
def _read(*p):
    return open(os.path.join(ROOT, *p), encoding="utf-8", errors="ignore").read()


sinc = _read("dynamic_frame", "include", "mgpu_shared.h")
sapi = _read("dynamic_frame", "producer", "mgpu_producer_api.h")
sprod = _read("dynamic_frame", "producer", "producer.cpp")
slink = _read("dynamic_frame", "faker_fg", "producer_link.cpp")
sbe = _read("dynamic_frame", "faker_fg", "backend_xefg.cpp")
ssl = _read("dynamic_frame", "faker_fg", "proxy_streamline.cpp")
s115 = _read("dynamic_frame", "modules", "115_marker.inc")
check("uint32_t fg_enabled;" in sinc and "uint32_t fg_valid;" in sinc and
      "kDfFgFlagValid" in sinc,
      "shared: DfSync 追加 fg_enabled/fg_epoch/fg_valid（偏移不变，老 producer 全零）")
check("#define MGPU_PRODUCER_VERSION      5u" in sapi and
      "void (*set_game_fg)(int enabled);" in sapi,
      "producer api v5：追加 set_game_fg（老 producer 没有 -> 消费者退回停发推断）")
check("df_set_game_fg(1);" in sprod and "MgpuProducerSetGameFg" in sprod and
      "api.set_game_fg = &MgpuProducerSetGameFg;" in sprod,
      "producer: 每次发布置 1，并导出门控入口（fakerFG 的 OFF 边沿）")
check("producer_game_fg(false);" in sbe and "producer_game_fg(true)" in ssl and
      "g_producer_api->version >= 5" in slink,
      "fakerFG: set_options 的 OFF/ON 都广播（版本检查让老 producer 安全跳过）")
check("g_df_sync->fg_valid == mgpu::kDfFgFlagValid" in s160 and
      "game DLSS-G flag = off" in s160 and "silent_ms > 500.0" in s160,
      "consumer: 只在 fg_valid 成立时才相信标志；ON 时保留 500 ms 停发兜底")
check("if (g_df_1x_mode) { return true; }" in s115 and
      "lock_marker_repair_allowed" in s115,
      "1X 盲填四角时空码（HDR 编码本来就在同一个 convert pass，不随 1X 关闭）")

print("\n== N. v0.1.79（R76）：1X 的 OSD / 指标必须说 1X 的话 ==")
# 1X 里 `g_fg_interp_actual` 还是上一次 RUN 的值，直接拿来显示/上报会说谎：
#   · OSD 「x3」而实际每拍 1 张真实帧；
#   · 跨卡预算（MB/Gbps）停在最后一次发布上（1X 没有任何拷贝）；
#   · mvN/pair health 只在配对成功时累加 -> 冻结的旧百分比；
#   · metrics 的 k / K_hold_frames、HITCH 的 expect 都按 x3 算。
s070 = _read("dynamic_frame", "modules", "070_osd.inc")
check("const unsigned osd_k = g_df_1x_mode" in s070 and
      'L"1X ARMED"' in s070 and 'L"1X FAULT"' in s070 and 'L"1X OFF"' in s070,
      "070: OSD 倍率在 1X 固定为 x1，并直接写出 1X OFF/ARMED/FAULT")
check("!g_df_1x_mode && g_ctl && in_fps > 1.0" in s070 and
      'L"   pair %u/%u"' in s070,
      "070: 1X 不显示跨卡预算（假 MB/G），mvN/health 换成 pair 进度")
check("if (g_df_1x_mode) { note_game_input(static_cast<uint64_t>(ts_ms)); }" in s160,
      "160: 1X 里输入节奏仍由 WGC arrival 喂（OSD 的 in/game 不是冻结值）")
check('j.Int("k", g_df_1x_mode ? 1 : static_cast<int>(g_fg_interp_actual + 1));' in s140 and
      "const int kfr = g_df_1x_mode ? 1" in s140,
      "140: metrics 的 k / K_hold_frames 在 1X 按 1 算")
check("!g_df_1x_mode && g_fg_interp_actual >= 1" in s140 and
      "(g_df_1x_mode ? 1.0" in s140,
      "140: HITCH 的 expect / out: 的 expected 在 1X 按 1 张算")

print("\n== O. v0.1.80（R77）：capture lane 不再强制无边框（VRR 黑屏闪烁） ==")
# 旧行为：IDXGIFactory2::CreateSwapChainForHwnd 无条件把标题的 FSE 链改写成 windowed
# （Windowed=TRUE / 去掉 ALLOW_MODE_SWITCH / Scaling=STRETCH）。双卡 capture lane 里
# fakerFG 不生成任何帧，这条默认处理只会制造“建链 windowed + 标题随后 SetFullscreenState”
# 两次模式切换 —— VRR 下正是黑屏闪烁的样子。
sdxgi = _read("dynamic_frame", "faker_fg", "proxy_dxgi.cpp")
sfgcfg = _read("dynamic_frame", "faker_fg", "faker_fg.cpp")
sfgi = _read("dynamic_frame", "faker_fg", "fg_internal.h")
check("const bool emulate_borderless =" in sdxgi and
      "title_fullscreen && (xefg_generates_in_process() || force_borderless())" in sdxgi,
      "dxgi: 只有本进程真的生成帧（或显式 ForceBorderless）才改写 FSE -> windowed")
check("keeping its own chain" in sdxgi and
      "return original(self, device, hwnd, desc, fs, restrict_to, out);" in sdxgi,
      "dxgi: capture lane 遇到 FSE 直接透传（标题自己的链/VRR 行为原样保留）")
check("bool xefg_generates_in_process()" in sfgcfg and
      "c.fg_output == static_cast<int>(FgOutputSink::XeFG) && c.fg_input != 0" in sfgcfg,
      "fakerFG: xefg_generates_in_process() 只看配置（FgOutput=Capture 不算生成）")
check("force_borderless_explicit" in sfgi and "force_borderless_explicit" in sfgcfg and
      "return cfg().force_borderless_explicit != 0 || xefg_generates_in_process();" in sfgcfg,
      "fakerFG: profile 默认不再模拟无边框；ini 显式 ForceBorderless=1 仍是逃生口")

print("\n== P. v0.1.82（R80）：窗口/DWM 兼容处理（VRR 黑屏闪烁） ==")
# 黑屏闪烁的机制：overlay 必须是**唯一的全屏可见窗口**，DWM 才会给它 independent flip、
# 面板才会跟着我们的 Present 走。0.1.80 的实测里它被三件事破坏：
#   --overlay-layered（分层窗口永远只能合成）、OSD 这个第二个 topmost 窗口、
#   以及空闲时 ShowWindow(HIDE/SHOW)。
check("if (g_df_pace_mode == 1 && !g_osd_explicit)" in s070 and
      "OSD suppressed under VRR" in s070,
      "070: VRR 下默认不建 OSD 窗口（第二个 topmost 会破坏 independent flip）")
check("if (!g_overlay_hide_on_idle) { return; }" in s140,
      "140: 默认不再 ShowWindow 隐藏/显示 overlay（每次都是一次 DWM 集合变化）")
check('L"--overlay-hide-on-idle"' in s160 and
      "if (wcsstr(GetCommandLineW(), L\"--osd\"))" in s160,
      "160: --overlay-hide-on-idle / --osd 两个逃生口都在")
check("a layered window can never be an" in s040 and
      "independent-flip surface" in s040,
      "040: --overlay-layered 会打印“破坏 independent flip”的警告")
sdxgi2 = _read("dynamic_frame", "faker_fg", "proxy_dxgi.cpp")
sbe2 = _read("dynamic_frame", "faker_fg", "backend_xefg.cpp")
check("const bool capture_lane = !xefg_generates_in_process()" in sdxgi2 and
      "xefg_capture_attach(game, queue, hwnd, d3d_device);" in sdxgi2,
      "dxgi: capture lane 原样创建标题的链并挂钩子（不替换成 libxess 链）")
check("void xefg_capture_attach(" in sbe2 and
      "the title keeps its own swap chain" in sbe2 and
      "fg_reset_swapchain_hook();" in sbe2,
      "backend: xefg_capture_attach 会把钩子移到新链上（关光追/改画质后 FG 能恢复）")

print("\n== Q. v0.1.83（R81）：游戏窗口必须在 overlay 下面（白点/闪烁） ==")
# 0.1.82 把“把游戏压到 overlay 下面”去掉了，代价是：只要游戏窗口跑到上面，用户看到的
# 就是游戏自己的画面 —— 那里有四角 marker（我们只在自己的画面里补），而且两个不同帧率
# 的可见窗口交替 = 闪烁。这一版恢复它（2 s 限流）并把真实邻居写进日志。
check("z-order: game window re-placed directly below the overlay" in s070 and
      "z-order: overlay=%p prev=%p next=%p game=%p topmost=%d" in s070,
      "070: 恢复“游戏在 overlay 正下方”（2 s 限流）+ 邻居日志")
# 脚本侧：VRR 基线不允许用 --mode（固定 Nx 会把输入锁到面板/N 并丢帧）。
sdf95 = _read("dynamic_frame", "scripts", "cp2077_df_test", "df_95_default_vrr.bat")
sdf95f = _read("dynamic_frame", "scripts", "cp2077_df_test", "df_95_fixed.bat")
check("--df-pace=vrr --df-k-pin" in sdf95 and "--mode " not in sdf95,
      "df_95: 不再带 --mode（固定 4x 在 78 fps 场景下会丢 60% 的帧 -> 黑闪）")
check("--df-pace=fixed" in sdf95f,
      "df_95_fixed: 固定刷新的 A/B（区分 VRR/LFC 与 DWM 合成）")

print("\n== R. v0.1.84（R82）：退出时把前台还给游戏（关闭终端才不闪的真因） ==")
# 实测：consumer 退出后 cmd 窗口在前台，它盖住游戏 borderless 全屏窗口 -> DWM 合成 ->
# 面板离开 independent flip -> 黑闪；关掉终端就好。修法 = 退出路径把游戏窗口抬回前台。
check("restore_game_foreground(why);" in s010 and
      "static void restore_game_foreground(const char* why)" in s020,
      "010/020: hard_exit 前 restore_game_foreground(游戏窗口抬回前台)")
check("game window brought back to the foreground" in s020,
      "020: 前台归还失败时也有日志（ok=%d, was fg=%p）")
srun = _read("dynamic_frame", "scripts", "cp2077_df_test", "df__run.bat")
check("AppActivate($_.Id)" in srun,
      "df__run.bat: 跑完把游戏窗口激活（控制台不再盖住它）")
sdf95b = _read("dynamic_frame", "scripts", "cp2077_df_test", "df_95_default_vrr.bat")
check("--interp 3 --interp-start 1" in sdf95b,
      "df_95: --unlock-mfg 的 4x 默认值被 --interp-start 1 压回 2x（开头 30 s 不再丢 60%）")

print("\n== S. v0.1.85（R83）：任何窗口盖住游戏/overlay 都会让面板离开 independent flip ==")
check("static void df_report_windows_above_overlay(HWND ovl)" in s070 and
      "visible window(s) above the overlay" in s070 and
      "overlay is the topmost visible window on the monitor" in s070,
      "070: 每 2 s 扫 overlay 之上的可见窗口，变化时打一行日志（归因用）")
check("df_report_windows_above_overlay(ovl);" in s070,
      "070: assert_topmost 里调用")
check("now > hb + 500" in sprod and "df_present_credit_wait" in sprod,
      "producer: 没有 consumer 心跳时 credit 回压自动关闭（只跑游戏不会被拖慢）")

print("\n== T. v0.1.86（R84）：没有 consumer 时 Present 钩子纯透传（归因用） ==")
# 实测：DLL 全关 + 真 nvngx → 不闪。说明闪与我们注入的东西相关。这一版把"没有 consumer"
# 的路径压成原生 DXGI（不 publish / 不写 GTS / 不画 marker），用 A/B 判断到底是谁。
check("if (!consumer_present_event()) {" in sbe2 and
      "Present hook is a pure pass-through" in sbe2,
      "backend: consumer 不在时 xefg_before_present 直接返回（纯透传）")
check("static bool consumer_present_event(void);" in sbe2,
      "backend: 前置声明在（xefg_before_present 比定义更早）")

print("\n== U. v0.1.87（R85）：记录标题的 Present 参数（FG 开时的 sync/flags） ==")
# FG 打开时 CP2077 常用 sync=0 / ALLOW_TEARING；在“窗口压在游戏上”（DWM 合成）时这类
# Present 是黑闪的候选。以前我们从没看过这组参数。
shook = _read("dynamic_frame", "faker_fg", "fg_swapchain_hooks.cpp")
check("static void note_present_params(UINT sync, UINT flags, const char* which)" in shook and
      'note_present_params(sync, flags, "Present")' in shook and
      'note_present_params(sync, flags, "Present1")' in shook,
      "hooks: Present/Present1 的 (sync, flags) 去重记录（前 8 组）")
check("static void make_present_composite_safe(UINT* sync, UINT* flags, const char* which)" in shook and
      'make_present_composite_safe(&sync_eff, &flags_eff, "Present")' in shook and
      'make_present_composite_safe(&sync_eff, &flags_eff, "Present1")' in shook,
      "R86: 撕裂式 Present（ALLOW_TEARING/sync=0）在 DWM 合成下改成 sync=1（黑闪的正解）")
check("int     force_vsync = 0;" in _read("dynamic_frame", "faker_fg", "fg_internal.h") and
      'ini_int(path, L"ForceVsync", 0)' in _read("dynamic_frame", "faker_fg", "faker_fg.cpp"),
      "R90: ForceVsync 默认 0 —— 不碰游戏 Present 参数（原版也是 sync=0+撕裂且不闪）")

print("\n== Y. v0.1.95（R92）：capture lane = 纯观察者（XeFG 执行层全部短路） ==")
# 目标形态：DLSSG 输入 + capture 输出。插值发生在消费卡上，游戏侧不该执行任何 FG，
# 也不该改动呈现语义（实测：改 sync=1 就把游戏从"自由提交"变成 vblank 阻塞）。
be = _read("dynamic_frame", "faker_fg", "backend_xefg.cpp")
hk = _read("dynamic_frame", "faker_fg", "fg_swapchain_hooks.cpp")
_mi = be.find("marker_probe_present();")
_gate = be.find("if (!xefg_local() || g_ctx == nullptr || xefg_paused())")
check(_mi > 0 and _gate > _mi,
      "R93: capture lane 仍然每帧画配对 marker（marker 在 xefg_local() 早退之前）")
check("if (!xefg_local()) { return; }    // capture lane: no XeFG present work at all" not in be,
      "R93: before_present 入口不再整体短路")
check("static bool xefg_local() { return cfg().fg_output == static_cast<int>(FgOutputSink::XeFG); }" in be,
      "backend: 单一判据 xefg_local()")
check("if (!xefg_local()) { return; }" in be and
      "if (!xefg_local() || g_ctx == nullptr) { return; }" in be and
      "if (!xefg_local()) { return false; }" in be,
      "xefg_pause / present_dispatch / before_present / xefg_frame_feedback / xefg_tag* 全部短路")
check("fg_hook_swapchain_observer(chain)" in be and "no XeFG context" in be,
      "capture attach: 只装观察者钩子，不创建 XeFG 上下文")
check("bool fg_hook_swapchain_observer(IDXGISwapChain* chain)" in hk and
      "observer hooks installed (%d) on %p - presentation untouched" in hk and
      "Present@%p Present1@%p same=%d" in hk and
      "g_observer ? flags : keep_flags(This, flags)" in hk,
      "hooks: 观察者模式只挂 Present/Present1/ResizeBuffers*，flags 原样转发")
check("bool    g_observer = false;" in hk and
      "    if (!g_observer) {\n        apply_pending_borderless(This);" in hk,
      "hooks: 观察者模式下不改无边框/waitable/Present 参数")

print("\n== X. v0.1.92（R89）：capture lane 不再触发 XeFG 的 pause/日志风暴 ==")
# 真机日志（用户 A/B 两轮，FG 开与关都闪）：
#   grep -c 'paused for 10 frames' -> 82702 行 / 2 分钟（≈720 次/秒），全部在游戏的
#   Present/Evaluate 线程上；而 xefg_pause 每次失败都 fprintf + fflush。
# 来源：capture lane 里我们不在本进程生成帧，XeFG 的 tag / SetPresentId 必然失败。
check("if (cfg().fg_output != static_cast<int>(FgOutputSink::XeFG)) { return; }" in
      _read("dynamic_frame", "faker_fg", "backend_xefg.cpp"),
      "present_dispatch: 非 XeFG 输出直接返回（不做 SetPresentId）")
check("harvested && provider_owns_output() &&" in
      _read("dynamic_frame", "faker_fg", "proxy_nvngx.cpp"),
      "upscaler lane: 只在真的拥有输出时才 xefg_tag_at_evaluate")
check("void xefg_pause(uint32_t frames, const char* why)" in
      _read("dynamic_frame", "faker_fg", "backend_xefg.cpp") and
      "xefg_pause(10, \"tag_eval\")" in _read("dynamic_frame", "faker_fg", "backend_xefg.cpp") and
      "(calls % 600) == 0" in _read("dynamic_frame", "faker_fg", "backend_xefg.cpp"),
      "xefg_pause: 带原因 + 日志抽样（前 20 次全记，之后 1/600）")
check("ForceVsync=0" in _read("dynamic_frame", "fakerFG.ini") and
      "QueryPerformanceCounter(&now)" in _read("dynamic_frame", "faker_fg", "fg_swapchain_hooks.cpp"),
      "R90: ini 里 ForceVsync=0 + present trace 用 QPC（GetTickCount64 是 15.6 ms 量化）")
check("static unsigned panel_hz()" in _read("dynamic_frame", "faker_fg", "fg_swapchain_hooks.cpp") and
      "over=%llu" in _read("dynamic_frame", "faker_fg", "fg_swapchain_hooks.cpp") and
      "GetDeviceCaps(dc, VREFRESH)" in _read("dynamic_frame", "faker_fg", "fg_swapchain_hooks.cpp"),
      "R91: present trace 打出面板 Hz 与超发计数（= 每秒提交数超过刷新率的次数）")

print("\n== W. v0.1.90/0.1.91（R87/R88）：FG 伪装 + 呈现链路 trace ==")
# 用户实测（3080 Ti，无 DLSS-G 硬件，cheat 让菜单里能开 FG）：
#   * 开 FG -> CP2077 把 V-Sync 强制灰掉（FG 呈现模式）；
#   * 只留我们的 nvngx_dlssg、把 dxgi.dll/fakerFG.dll 全 .off、无 consumer、叠加窗口 -> 闪。
# 所以"闪"来自游戏自己的 FG 呈现模式：这张卡上没有真正的 FG 后端接管呈现。
# v0.1.91 纠正：不把 FG 可用性挂在桥接上（用户先开游戏、后开桥接，这才是直觉），
# 默认永远可用 + 记录呈现链路，用来 diff 出"FG 开/关"到底差哪一步。
finternal = _read("dynamic_frame", "faker_fg", "fg_internal.h")
ffaker    = _read("dynamic_frame", "faker_fg", "faker_fg.cpp")
prov      = _read("dynamic_frame", "faker_fg", "provider.cpp")
hooks     = _read("dynamic_frame", "faker_fg", "fg_swapchain_hooks.cpp")
ini       = _read("dynamic_frame", "fakerFG.ini")
ini_full  = _read("dynamic_frame", "fakerFG.full.ini")
check("int     fg_backend_ours = 1;" in finternal and
      "int     fg_available_always = 1;" in finternal and
      "int     fg_trace = 1;" in finternal,
      "Config: FgBackendOurs=1 / FgAvailableAlways=1（伪装本身）/ FgTrace=1")
check('ini_int(path, L"FgBackendOurs", 1)' in ffaker and
      'ini_int(path, L"FgAvailableAlways", 1)' in ffaker and
      'ini_int(path, L"FgTrace", 1)' in ffaker,
      "cfg: 三个键都从 [fakerFG] 解析，默认全 1")
check("bool bridge_live()" in prov and
      "if (c.fg_available_always == 0 && !bridge_live())" in prov,
      "provider: 只有 FgAvailableAlways=0 才把可用性挂到桥接（诊断路径，默认不走）")
check("return c.fg_backend_ours != 0 &&" in prov,
      "provider_capture_dlssg: FgBackendOurs=0 时不再捕获（真正的纯转发）")
check("void trace_present(UINT sync, UINT flags, bool present1)" in hooks and
      'logf("xefg: present %.0f/s' in hooks and
      "trace_present(sync, flags, false);" in hooks and
      "trace_present(sync, flags, true);" in hooks,
      "hooks: Present 的 (sync,flags) 分布 + 帧率 + 帧间隔（每 2 s 一行）")
check("void trace_chain_desc(IDXGISwapChain* chain, const char* why)" in hooks and
      'trace_chain_desc(This, "ResizeBuffers1")' in hooks and
      'trace_chain_desc(chain, "hooked");' in hooks,
      "hooks: 链的 desc（buffers/effect/flags/format/refresh）变化时记一行")
check("PFN_SetMaxLatency" in hooks and "hk_set_max_latency" in hooks and
      'xefg: SetMaximumFrameLatency' in hooks,
      "hooks: SetMaximumFrameLatency（槽 31）只观察不改")
check("o_resize1       = (vt[36] != nullptr)" in hooks and "hook(36," in hooks and
      "vt[39]" not in hooks,
      "hooks: ResizeBuffers1 用槽 36（以前 39 越界，D3D12 的重建链一次都没看到）")
check("FgAvailableAlways=1" in ini and "FgAvailableAlways=1" in ini_full and
      "FgTrace=1" in ini and "FgTrace=1" in ini_full,
      "两份 ini：FgAvailableAlways=1 + FgTrace=1")
check("--wait-window=240" in _read("dynamic_frame", "scripts", "cp2077_df_test", "df__run.bat"),
      "df__run.bat 传 --wait-window=240（桥接先起也照样能用）")
check("--wait-window=" in _read("dynamic_frame", "modules", "160_main.inc") and
      "g_wait_window_sec" in _read("dynamic_frame", "modules", "010_platform.inc"),
      "consumer: --wait-window=<sec> 等游戏窗口（任意启动顺序都能用）")

print("\n== V. v0.1.89（R87）：Present/ResizeBuffers 的 HRESULT + 允许 ALLOW_TEARING 变化 ==")
# 0.1.88 把撕裂式 Present 规整成 sync=1 之后闪烁仍在 -> 还有别的失败点：
# 很多引擎收到 DXGI_STATUS_OCCLUDED 就会整帧清黑；ResizeBuffers 的 flags 被钉住也会
# 让“链没有撕裂位、Present 却要撕裂”的半状态成立。
check("static void note_present_result(HRESULT hr, const char* which)" in shook and
      'note_present_result(hr, "Present")' in shook and
      'note_present_result(hr, "ResizeBuffers")' in shook,
      "hooks: Present/Present1/ResizeBuffers/ResizeBuffers1 的失败 HRESULT 各记一次")
check("ResizeBuffers allows ALLOW_TEARING" in shook and
      "if (((desc.Flags ^ flags) & ~tear) == 0" in shook,
      "keep_flags: 允许 ALLOW_TEARING 位变化（其余位仍钉住）")

print("\n== G. v0.1.67（R64）：k-pin 的迟滞（边界抖动不再翻档） ==")

# 探针单次噪声 37–43（±8%），k=3/4 的边界在 f_cap≈34.3。纯 round 会在边界来回翻；
# 这里要求 want 越过 (k±0.5±band) 才换档。
def k_pin_pick(want, k_prev, kmin, kmax, band):
    if not (want > 0.5):
        return k_prev if k_prev >= kmin else kmin
    nearest = int(want + 0.5)
    nearest = max(kmin, min(kmax, nearest))
    if k_prev < kmin or k_prev > kmax:
        return nearest
    if nearest == k_prev:
        return k_prev
    band = max(0.0, band)
    if nearest > k_prev:
        if want < k_prev + 0.5 + band:
            return k_prev
    else:
        if want > k_prev - 0.5 - band:
            return k_prev
    return nearest

PICK_K = [
    (3.07, 3, 2, 4, 0.15, 3),   # 实测稳态（f_cap 39.1）-> 保持 3
    (3.60, 3, 2, 4, 0.15, 3),   # 边界内 -> 迟滞保住 3
    (3.70, 3, 2, 4, 0.15, 4),   # 越过 3.65 -> 4
    (2.40, 3, 2, 4, 0.15, 3),   # 下边界内 -> 保持 3
    (2.30, 3, 2, 4, 0.15, 2),   # 越过 2.35 -> 2
    (5.00, 3, 2, 4, 0.15, 4),   # 大于 kmax -> 4
    (1.00, 3, 2, 4, 0.15, 2),   # 小于 kmin -> 2
    (3.60, 3, 2, 4, 0.00, 4),   # band=0 -> 纯 round
    (2.40, 3, 2, 4, 0.00, 2),
    (3.40, 4, 2, 4, 0.15, 4),   # 从 4 降到 3 需 want <= 3.35 -> 保持 4
    (3.30, 4, 2, 4, 0.15, 3),   # 越过 3.35 -> 3
    (0.00, 3, 2, 4, 0.15, 3),   # 无测量 -> 保持
    # band=0（默认）：纯 round，不损失输出
    (3.60, 3, 2, 4, 0.00, 4),
    (3.50, 3, 2, 4, 0.00, 4),
    (3.49, 3, 2, 4, 0.00, 3),
    (3.50, 4, 2, 4, 0.00, 4),
    (3.49, 4, 2, 4, 0.00, 3),
    (2.49, 3, 2, 4, 0.00, 2),
]
for want, kp, kmin, kmax, band, want_k in PICK_K:
    got = k_pin_pick(want, kp, kmin, kmax, band)
    check(got == want_k, "k_pin_pick(want=%.2f,k=%d,band=%.2f) -> %d（期望 %d）"
          % (want, kp, band, got, want_k))
check("static inline UINT df_k_pin_pick(" in s040,
      "df_k_pin_pick 在 040（纯函数，可离线编译）")
check("static double    g_df_k_pin_band = 0.0;" in s040,
      "040: 迟滞默认关（band=0 = 纯 round，不牺牲输出；--df-k-pin-band 仅用于 A/B）")
check("static uint32_t  g_df_probe_starts" in s040 and
      "static uint32_t  g_df_k_pin_holds" in s040 and
      "static uint32_t  g_df_probe_interval_ms" in s040,
      "R64 的探针/迟滞计数器在 040")
check('L"--df-k-pin-band="' in s160 and
      "df_k_pin_pick(want, k, 2, kmax, g_df_k_pin_band)" in s160,
      "160: k-pin 走迟滞函数（--df-k-pin-band=0 可退回纯 round）")
check("now_ms < dwell_until" in s160 and "++g_df_k_pin_holds" in s160,
      "160: k-pin 服从 dwell，并记录迟滞保住 k 的次数")
check("const double frac = std::fabs(want_probe - std::floor(want_probe + 0.5));" in s160 and
      "const bool near_boundary = (frac > 0.30);" in s160 and
      "const ULONGLONG cap = 20000;" in s160,
      "160: 探针退避改为边界感知（稳态 20 s，边界 8 s）")
check("const UINT ttl_interval = (probe_interval_ms > 0) ? probe_interval_ms" in s160 and
      "probe_ttl_ms = static_cast<ULONGLONG>(ttl_interval) + 15000;" in s160,
      "160: f_cap 的 TTL 跟实际探针间隔（旧版用基准 8 s，退避后会过期）")
check("(g_df_pace_idle == 0)" in s160,
      "160: idle（菜单/加载）不探针")
check('j.Int("K_probe_starts"' in s140 and 'j.Int("K_k_pin_holds"' in s140 and
      'j.Int("K_probe_interval_ms"' in s140 and 'j.Num("K_f_cap_age_ms"' in s140,
      "140: 探针调度/迟滞进入 metrics")

if CXX is not None:
    print("\n== H. 把 df_k_pin_pick 原文抽出来编译，逐例对照 ==")
    start = s040.index("static inline UINT df_k_pin_pick(")
    open_idx = s040.index("{", start)
    depth = 0
    end = None
    for i in range(open_idx, len(s040)):
        if s040[i] == "{":
            depth += 1
        elif s040[i] == "}":
            depth -= 1
            if depth == 0:
                end = i + 1
                break
    fn = s040[start:end]
    cases_k = [(w, kp, kmin, kmax, band) for w, kp, kmin, kmax, band, _ in PICK_K]
    probe = """
#include <cstdio>
typedef unsigned int UINT;
%s
int main() {
    const double cases[][5] = {
%s
    };
    for (unsigned c = 0; c < sizeof(cases)/sizeof(cases[0]); ++c) {
        printf("%%u\\n", df_k_pin_pick(cases[c][0], (UINT)cases[c][1],
               (UINT)cases[c][2], (UINT)cases[c][3], cases[c][4]));
    }
    return 0;
}
""" % (fn, ",\n".join("        {%.17g, %.1f, %.1f, %.1f, %.17g}" % t for t in cases_k))
    with tempfile.TemporaryDirectory() as td:
        srcf = os.path.join(td, "kpin.cpp")
        exe = os.path.join(td, "kpin.exe" if os.name == "nt" else "kpin.out")
        open(srcf, "w", encoding="utf-8").write(probe)
        r = subprocess.run([CXX, "-O0", "-std=c++17", srcf, "-o", exe],
                           capture_output=True, text=True)
        if r.returncode != 0:
            check(False, "df_k_pin_pick 编译失败：%s"
                  % (r.stderr.strip().splitlines()[-3:] or ""))
        else:
            out = subprocess.run([exe], capture_output=True, text=True).stdout.split()
            got = [int(x) for x in out]
            want = [k_pin_pick(*c) for c in cases_k]
            check(got == want, "C++ 与 Python 逐例一致（%d 例）" % len(want))

print("\n%d checks, %d failure(s)" % (checks, fails))
sys.exit(1 if fails else 0)
