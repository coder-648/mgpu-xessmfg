#!/usr/bin/env python3
"""T0 + T2 + T3：R16 的结构、时间轴行为与事件/指标契约。

分三层（T1 的纯函数真编译在 check_compile.py）：
  T0  源码结构：纯函数在 040、160 不留定义、调用 11 参、开关/事件/指标齐全、括号配平
  T2  状态机仿真：S1–S11（stale probe / 封档 / epoch / 影子区间 / 换档率）
  T3  契约：events.jsonl 与 windows.jsonl 的字段名与取值域

T2 用的是 `sim.py` —— 它与 040/160 同构，且 T1 已用**真代码**逐例校过它的
`pick_f_cap` / `band_pick` / `band_apply`。
"""
import importlib.util
import json
import os
import random
import re
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
sys.path.insert(0, HERE)
import sim  # noqa: E402
import physical as ph  # noqa: E402  （P0：物理闭环 + R16–R18 控制器）
import replay as rp  # noqa: E402   （P3：真机 windows.jsonl 反事实回放）

# 真实动态波动模型：复用 tests/df_sandbox/sim.py 的 SCENARIOS（wave_slow / wave_edge /
# step_up …），而不是在 df_cap 里另写一条正弦。这样"真波形"只有一份定义。
_spec = importlib.util.spec_from_file_location(
    "df_sandbox_sim", os.path.join(ROOT, "tests", "df_sandbox", "sim.py"))
_sb = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(_sb)
WAVES = _sb.SCENARIOS

MAIN = os.path.join(ROOT, "dynamic_frame", "modules", "160_main.inc")
CAD = os.path.join(ROOT, "dynamic_frame", "modules", "040_cadence.inc")
MET = os.path.join(ROOT, "dynamic_frame", "modules", "012_metrics.inc")

checks = 0
fails = 0


def check(cond, msg):
    global checks, fails
    checks += 1
    if not cond:
        fails += 1
    print("[ %s ] %s" % ("ok" if cond else "FAIL", msg))


def read(p):
    return open(p, encoding="utf-8", errors="ignore").read()


def braces(s):
    """注释/字符串感知的括号计数。"""
    i, n, o, c = 0, len(s), 0, 0
    while i < n:
        if s.startswith("//", i):
            j = s.find("\n", i)
            i = n if j < 0 else j
            continue
        if s.startswith("/*", i):
            j = s.find("*/", i + 2)
            i = n if j < 0 else j + 2
            continue
        ch = s[i]
        if ch in "\"'":
            q = ch
            i += 1
            while i < n:
                if s[i] == "\\":
                    i += 2
                    continue
                if s[i] == q:
                    i += 1
                    break
                i += 1
            continue
        if ch == "{":
            o += 1
        elif ch == "}":
            c += 1
        i += 1
    return o, c


def call_argc(s, name):
    """数一次调用里的顶层参数个数（用来钉住 11 参）。"""
    k = s.index(name + "(") + len(name) + 1
    depth = 1
    args = 1
    while k < len(s) and depth > 0:
        ch = s[k]
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth -= 1
        elif ch == "," and depth == 1:
            args += 1
        k += 1
    return args


main_src = read(MAIN)
cad_src = read(CAD)
met_src = read(MET)
frame_src = read(os.path.join(ROOT, "dynamic_frame", "modules", "140_frame.inc"))
render_src = read(os.path.join(ROOT, "dynamic_frame", "modules", "013_render_side.inc"))
sh_src = read(os.path.join(ROOT, "dynamic_frame", "include", "mgpu_shared.h"))
prod_src = read(os.path.join(ROOT, "dynamic_frame", "producer", "producer.cpp"))

# ---------------------------------------------------------------- T0 结构
print("== T0. 源码结构 ==")
check(all(x in cad_src for x in ("struct DfCapPick", "df_pick_f_cap(", "df_band_pick(",
                                 "df_band_apply(", "df_cap_src_name(")),
      "040 里有四个纯函数")
check("static inline DfCapPick df_pick_f_cap" in cad_src and
      "static inline DfCapPick df_pick_f_cap" not in main_src,
      "纯函数定义在 040（160 里不许有——那是 main() 内的局部函数）")
check(call_argc(main_src, "df_pick_f_cap") == 11,
      "160 的调用仍是 11 参（实际 %d）" % call_argc(main_src, "df_pick_f_cap"))
check(all(x in main_src for x in ("--df-cap-hold=0", "--df-cap-band=shadow",
                                  "--df-cap-band=on", "--df-underfill-guard=0")),
      "三个开关的解析都在 160")
check("g_df_underfill_ticks = 0;" in main_src and
      "K_underfill" in (met_src + frame_src),
      "稳态欠供监测有状态、epoch 清零与指标")
check("consumer_ok && cost_ok" in main_src and "g_rs_cons_busy < 0.95" in main_src and
      "df_cost_per_out(cur) < refresh_ms()" in main_src,
      "欠供归因带消费卡/单帧成本两道门（不把我们的问题记成游戏能力）")
# v0.1.56（R53）：单帧成本改用**真 GPU 时间**（g_gpu_ours_ms/k），CPU 口径含 Present
# 阻塞等待，会把"我们在等 vblank"记成"我们太贵"。
check("g_gpu_ours_ms / static_cast<double>(kk)" in main_src,
      "单帧成本口径是真 GPU 时间（R53）")
# v0.1.57（R54）：content_eff 必须就是 k·f_est。真机 81（0.1.56）实测 `g_frames` 数的是
# **Present 调用**（每拍 1 次，k 张在内部出完），把它当帧数会得到输入速率（40 vs 117）；
# 而 0.1.53 的 ×(1−rep) 又是对 f_est 的二次扣减。
check("const double content_eff = content_hz;" in main_src,
      "content_eff = k x f_est（无 (1-rep) 二次扣减，R54）")
check("probe_disturbed" in main_src and
      "now_ms < g_df_probe_until_ms + 1000" in main_src,
      "探针窗口（及之后 1 s）不参与欠供归因")
check("capped_attr_ok" in main_src,
      "capped 证据也带消费卡/单帧成本归因门（R20）")
# v0.1.31（R29）：AIMD 监督者\.
check("df_pace_period(" in cad_src and "g_df_pace_period_ms" in main_src and
      "--df-pace=vrr" in main_src and "K_pace_mode" in frame_src,
      "R41：自有呈现时钟（fixed/vrr + idle 门控）有开关、有指标")
check("gpu_frame_span_us" in sh_src and "df_gts_frame" in prod_src and
      "K_gpu_frame_ms" in frame_src,
      "R49：每帧 GPU 完成时间戳（游戏队列上的 EndQuery+Resolve）贯通到指标")
check("g_df_aimd_full_ticks >= 15" in main_src and "now_ms + 300000" in main_src and
      "trial failed" in main_src,
      "R47：降档只靠 content 稳定 15 s + 1 s 验证；不再用任何 GPU 派生量")
check("same_gpu" in main_src and "ours_too_big" in main_src and
      "pack_luid(g_consumer_desc.AdapterLuid) == g_producer_luid" in main_src,
      "R43：A18b 只在消费卡 != 渲染卡时生效；单卡用我们的每输出成本判断")
check("K_vb_miss" in frame_src and "g_df_vb_miss" in cad_src and
      "g_df_vb_miss" in main_src,
      "R40：presenter 自己的 vblank 契约有指标（漏拍数 / 迟到均值 / 最大值）")
check("K_game_gpu_pct" in frame_src and "g_rs_game_busy" in render_src and
      "df_gpu_cap_update" in render_src,
      "R33：渲染卡忙时（PDH pid+luid 的 3D）进 windows")
check("rt_abs" in frame_src and "v >= 1.00 && v <= 1.10" in main_src,
      "R38：headroom 下限 1.00（<1 在固定刷新上必然越过 vblank）")
check("--df-aimd-low=" in main_src and "g_df_aimd_low" in cad_src,
      "--df-aimd-low 可放宽升档门槛（55 限帧那组的取舍开关）")
check("df_aimd_pick(" in cad_src and "df_aimd_pick(cur, content_eff" in main_src,
      "AIMD 纯函数在 040、调用在 160（content/own 闭环）")
check("--df-supervisor=legacy" in main_src and "--df-supervisor=aimd" in main_src and
      "static int       g_df_supervisor = 1;" in cad_src,
      "--df-supervisor 开关（默认 aimd，legacy 可回滚）")
check("df aimd: k=%u -> %u" in main_src and "g_df_aimd_dwell_until" in main_src and
      "g_df_aimd_seal" in cad_src,
      "AIMD 有 dwell / 封档 / 一次性日志")
check("g_df_aimd_short_ticks < 2" in main_src and "why_aimd" in main_src,
      "R39：深缺口连续 2 拍才升档（k=2 的 94-98% 抖动不触发）")
check("df_pub_ring_median_hz(" in cad_src and "df_pub_ring_median_hz(probe_pub0" in main_src
      and "pub_ring_caps & mgpu::kDfSyncCapPubRing" in cad_src,
      "探针优先用 per-pub 环形缓冲的中位间隔（R26）")
check("gap_us[m / 2]" in cad_src, "中位间隔在 040（纯算术，可离线验）")
check("probe_allowed = (cur >= 1) && (cur != 2)" in main_src and "|| (cur == 1)" in main_src,
      "k=1 允许探针、k=2 不允许（60 = vsync 锁，放开 350 ms 会把它打进半速）")
check("probe_interval_ms" in main_src and "near_boundary = (frac > 0.30)" in main_src and
      "const ULONGLONG cap = 20000" in main_src and
      "probe_ttl_ms = static_cast<ULONGLONG>(ttl_interval) + 15000" in main_src,
      "探针周期自适应退避（边界感知、上限 20 s；TTL 跟实际间隔）")
# v0.1.27（R25）：k=2 边界塌陷
check("starving" in main_src and "f_est < 0.85 * target_now" in main_src,
      "欠供监测有'输入远低于目标'分支（wait=0.7 时也能发现 30x2）")
check('dm_event("pacer_lock"' in main_src and 'df lock: content' in main_src,
      "R28：pacer 锁的诊断事件（不是改 k）")
check("df_pub_ring_median_hz" in cad_src and "free_hz" in main_src and
      "g_df_wait_share" in main_src,
      "R28：free = f/(1-wait) 仍用于锁诊断")
check("rt_abs" in frame_src and "k_now * vb" in frame_src and
      "g_fg_rt_fed_ms" in frame_src,
      "R34：frameRenderTime = k*vblank（绝对预算，闭环不可能成立）")
check("0.10 * c_hz" in main_src, "降档裁决门槛 0.90R（与 8-10% 的带宽一致）")
check("fill_enough" in main_src and "L2 blocked (f_cap=" in main_src,
      "L2 要求 f_cap 能填满面板（固定刷新下 1x 不会变成 120 Hz 重复帧）")
check(main_src.count("probe_prev_free >") >= 2 and
      "probe_prev_free = probe_f_free" in main_src,
      "解封 / 推翻 f_avail 需要连续两次探针（R18）")
check("df cap: hold=%s, band=%s" in main_src, "启动日志打印 hold/band")
check(all(x in cad_src for x in ("g_df_cap_hold", "g_df_epoch", "g_df_capped_ticks",
                                 "g_df_f_avail_hz", "g_df_f_avail_ms",
                                 "g_df_trial_result", "g_df_f_lo", "g_df_f_hi",
                                 "g_df_band_would", "g_df_cap_band")),
      "R16 的十个状态量都在 040")
check(all(x in main_src for x in ("g_df_capped_ticks = 0;",
                                  "g_df_f_avail_hz = 0.0; g_df_f_avail_ms = 0;",
                                  "g_df_f_lo = 0.0; g_df_f_hi = 0.0; g_df_band_would = 0;")),
      "epoch 清零块确实清掉了新状态")
check(len(re.findall(r"DfStep\{0\.0, 0, 3000, 0, 0\.0, 0\}", main_src)) >= 2,
      "DfStep 聚合初始化是 6 个字段（两处）")
check(all(x in main_src for x in ("stp.reason == 2", "stp.seal_f_avail",
                                  "probe_free_ms > stp.seal_ms")),
      "欠供封档按'更新的探针'解锁")
check("probe_free_ms > g_df_f_avail_ms" in main_src,
      "粘性 f_avail 只被更新的探针推翻")
mo, mc = braces(main_src)
check(mo == mc, "160 括号配平（%d/%d）" % (mo, mc))
co, cc = braces(cad_src)
check(co == cc, "040 括号配平（%d/%d）" % (co, cc))


# ---------------------------------------------------------------- T2 时间轴
def changes(tr):
    out, prev = [], None
    for x in tr:
        if prev is not None and x["k"] != prev:
            out.append((x["t"], x["k"]))
        prev = x["k"]
    return out


def at(tr, t_ms):
    return tr[t_ms // 1000]


def trials(ctl, result=None):
    return [e for k, e in ctl.events
            if k == "trial" and (result is None or e["result"] == result)]


def max_per_window(tr, win_ms=60000):
    ts = [t for t, _k in changes(tr)]
    return max((sum(1 for u in ts if t <= u < t + win_ms) for t in ts), default=0)


print("== T2. 状态机仿真 ==")

# S1：stale probe 60 + 限帧 50，起点 k=2
ctl1, tr1 = sim.run(dict(capability=60, limiter=50, start_k=2,
                         probes=[(-1000, 60.0)], first_probe_ms=30000), 180)
ch1 = changes(tr1)
check(tr1[-1]["k"] == 3, "S1 终点 k=%d（期望 3）" % tr1[-1]["k"])
check(1 <= ctl1.switches <= 2, "S1 换档 %d 次（期望 1–2）" % ctl1.switches)
check(all(t < 10000 for t, _k in ch1), "S1 10 s 后零换档：%s" % ch1)
check(abs(at(tr1, 10000)["f_avail"] - 50.0) < 0.5,
      "S1 10 s 时 f_avail=%.1f（期望 50）" % at(tr1, 10000)["f_avail"])
check(any(x["src"] == 5 for x in tr1), "S1 出现过 src=capped（P0 生效）")

# S2：无限帧，能力 60
ctl2, tr2 = sim.run(dict(capability=60, start_k=3, probes=[(-1000, 60.0)],
                         first_probe_ms=30000), 180)
check(tr2[-1]["k"] == 2 and ctl2.switches == 1,
      "S2 k=2 且换档 1 次（实际 k=%d / %d 次）" % (tr2[-1]["k"], ctl2.switches))

# S3：场景变重 60 -> 45
ctl3, tr3 = sim.run(dict(capability=60, start_k=2, probes=[(-1000, 60.0)],
                         first_probe_ms=30000, capability_at=[(60000, 45.0)]), 180)
ch3 = changes(tr3)
check(tr3[-1]["k"] == 3 and ctl3.switches <= 2,
      "S3 变重后回到 k=3（切换 %d 次）" % ctl3.switches)
check(any(58000 <= t <= 66000 and k == 3 for t, k in ch3), "S3 60 s 附近升到 k=3：%s" % ch3)
# v0.1.27：k=2 不探针，所以 60 s 时 f_cap 由**中位数**（src=2）给出 45，
# 而不是等 30 s 的那次探针（它已经被跳过）。
check(abs(at(tr3, 62000)["f_cap"] - 45.0) < 0.5 and at(tr3, 62000)["src"] == 2,
      "S3 f_cap=%.1f src=%d（变重由中位数识别）" % (at(tr3, 62000)["f_cap"],
                                                   at(tr3, 62000)["src"]))

# S4：stale 60 -> 探针回到 50；首次升档失败即封档
ctl4, tr4 = sim.run(dict(capability=60, limiter=50, start_k=3,
                         probes=[(-1000, 60.0)], first_probe_ms=30000), 180)
t4 = trials(ctl4, 2)
check(ctl4.switches == 2, "S4 换档 2 次（试验 + 回滚），实际 %d" % ctl4.switches)
check(len(t4) == 1 and abs(t4[0]["f_avail"] - 50.0) < 0.5,
      "S4 一次欠供试验，f_avail=50（实际 %s）" % [x["f_avail"] for x in t4])
check(abs(ctl4.steps[2].seal_f_avail - 50.0) < 0.5, "S4 k=2 的封档记住了 f_avail=50")
check(all(t < 10000 for t, _k in changes(tr4)), "S4 10 s 后不再重试")

# S4b：探针持续 60（测量 bug 的对抗场景）——重试只能跟着探针节奏，不能 3 s 一循环
ctl4b, tr4b = sim.run(dict(capability=60, limiter=50, start_k=3,
                           probe_fixed=60.0), 180)
t4b = [x["t"] for x in trials(ctl4b, 2)]
gaps = [b - a for a, b in zip(t4b, t4b[1:])]
check(len(t4b) >= 2 and min(gaps) >= 25000,
      "S4b 重试间隔 ≥25 s（探针周期 30 s − 1.5 s 裁决滞后；实际 %s）" % gaps)

# S5：stale 60 之后探针 55（证据不足）
ctl5, tr5 = sim.run(dict(capability=60, limiter=50, start_k=3,
                         probes=[(-1000, 60.0)], first_probe_ms=30000,
                         probe_fixed=55.0), 180)
check(ctl5.switches == 2 and all(t < 10000 for t, _k in changes(tr5)),
      "S5 只有首次试验，之后不再尝试（%d 次）" % ctl5.switches)

# S6：120 s 解除限帧 + 探针 62 -> 封档解除并兑现
ctl6, tr6 = sim.run(dict(capability=60, limiter=50, start_k=3,
                         probes=[(-1000, 60.0)], first_probe_ms=30000,
                         limiter_at=[(120000, 60.0)]), 180)
ch6 = changes(tr6)
check(tr6[-1]["k"] == 2, "S6 限帧解除后回到 k=2（实际 %d）" % tr6[-1]["k"])
check(any(t >= 120000 and k == 2 for t, k in ch6), "S6 120 s 后发生换档：%s" % ch6)
check(len(trials(ctl6, 1)) == 1, "S6 有一次兑现的试验（result=1）")

# S7：epoch -> 状态全清，重启首拍不算换档
ctl7, tr7 = sim.run(dict(capability=60, limiter=50, start_k=3,
                         probes=[(-1000, 60.0)], first_probe_ms=30000,
                         epoch_at=[30000]), 60)
late = [e for k, e in ctl7.events if k == "k_switch" and e["t"] >= 30000]
check(ctl7.epoch == 1 and not late, "S7 epoch 后没有新的 k_switch（%d 条）" % len(late))
check(ctl7.switches == 2, "S7 换档仍只有重启前的 2 次（实际 %d）" % ctl7.switches)

# S8/S9/S10：能力区间（R26 之后 8-10% 的带宽已经把"不确定度"吸收掉了：
# lo/hi 只在 ±2% 内展开，而带宽是 10%，所以区间结论与点估计一致 —— P4 退化为
# **诊断**（K_f_lo/K_f_hi 用来解释"为什么没换档"），不再是独立决策源）。
ctl8, tr8 = sim.run(dict(capability=59, start_k=3, probes=[(-1000, 59.0)],
                         first_probe_ms=30000, cap_band=1), 60)
check(ctl8.switches <= 1 and tr8[-1]["k"] == 2,
      "S8 shadow：点估计生效（k=2，%d 次换档）" % ctl8.switches)
check(all(x["k"] == 2 for x in tr8[4:]), "S8 shadow 之后不再抖动")

ctl9, tr9 = sim.run(dict(capability=59, start_k=3, probes=[(-1000, 59.0)],
                         first_probe_ms=30000, cap_band=2), 60)
check(ctl9.switches <= 1 and tr9[-1]["k"] == tr8[-1]["k"],
      "S9 band=on 与 shadow 同解（%d/%d 次换档）" % (ctl9.switches, ctl8.switches))

ctl10, tr10 = sim.run(dict(capability=62, start_k=3, probes=[(-1000, 62.0)],
                           first_probe_ms=30000, cap_band=2), 60)
check(ctl10.switches == 1 and tr10[-1]["k"] == 2,
      "S10 band=on：f=62 足以减 k（%d 次）" % ctl10.switches)

# S11：任意 60 s 窗口的换档数 ≤2。
# S4b 是"探针持续 60"的对抗场景（测量 bug），它的重试必然跟着探针周期走，
# 所以单独用"重试间隔"约束（上面那条），不参与这条换档率判据。
for name, tr in (("S1", tr1), ("S3", tr3), ("S6", tr6)):
    n = max_per_window(tr)
    check(n <= 2, "%s 任意 60 s 窗口换档 %d 次（判据 ≤2）" % (name, n))

# ---------------------------------------------------------------- T2b 真实波形
print("== T2b. 真实动态波动（复用 df_sandbox 的 SCENARIOS） ==")


def revert_delay(ctl, failed):
    for k, x in ctl.events:
        if k == "k_switch" and x["bound_by"] == "judge_revert" and x["t"] > failed["t"]:
            return x["t"] - failed["t"]
    return None


def justified(ctl, name):
    bad = [(k, x) for k, x in ctl.events if k == "k_switch" and
           x["bound_by"] not in ("capability", "judge_revert")]
    check(not bad, "%s 的换档全部归因于 capability/judge_revert：%s" % (name, bad[:2]))


# S12：wave_slow（52±8 @25 s）——能力在 44–60 之间摆，峰值才够 k=2
ctl_w, tr_w = sim.run(dict(capability=52, capability_fn=WAVES["wave_slow"]["f"],
                           probe_period_ms=8000, start_k=3), 300)
ks = [x["k"] for x in tr_w]
share3 = ks.count(3) / float(len(ks))
check(share3 >= 0.85, "S12 wave_slow：k=3 占 %.1f%%（≥85%%）" % (100.0 * share3))
check(ctl_w.switches <= 10, "S12 换档 %d 次 / 300 s（≤10）" % ctl_w.switches)
justified(ctl_w, "S12")
f_w = trials(ctl_w, 2)
gaps = [b["t"] - a["t"] for a, b in zip(f_w, f_w[1:])]
check(not gaps or min(gaps) >= 8000,
      "S12 失败试验（如有）的重试间隔 ≥8 s（%s）" % gaps)
check(all(revert_delay(ctl_w, e) is not None and revert_delay(ctl_w, e) <= 2000
          for e in f_w),
      "S12 失败试验都在 2 s 内回滚")

# S13：wave_edge（60±2 @10 s）——能力持续跨 58.8，跟踪换档是**合法**的，
# 要钉的是：每次失败都回滚、重试跟着探针周期、没有 3 s 循环。
ctl_e, tr_e = sim.run(dict(capability=60, capability_fn=WAVES["wave_edge"]["f"],
                           probe_period_ms=8000, start_k=3), 300)
rate = ctl_e.switches * 60.0 / 300.0
# 判据 12 而不是 8：2 拍欠供监测把这一组的欠供从 17.3% 压到 10.3%，代价是换档
# 6.4→9.2 次/分钟。两者都是"节拍被打断"，属于 Pareto 取舍，不硬判一个赢家；
# 这里只钉住"没有失控"（≤12/min）与下面"失败必须回滚/重试有界"。
check(rate <= 12.0, "S13 wave_edge：%.1f 次/分钟（跟踪+监测；判据 ≤12）" % rate)
justified(ctl_e, "S13")
f_e = trials(ctl_e, 2)
ok_e = trials(ctl_e, 1)
check(ctl_e.switches <= 4, "S13 迟滞带内稳定：换档 %d 次（≤4）、兑现 %d" % (ctl_e.switches, len(ok_e)))
check(all(revert_delay(ctl_e, e) is not None and revert_delay(ctl_e, e) <= 2000
          for e in f_e),
      "S13 失败试验都在 2 s 内回滚（%d 次）" % len(f_e))
gaps_e = [b["t"] - a["t"] for a, b in zip(f_e, f_e[1:])]
check(not gaps_e or min(gaps_e) >= 8000, "S13 失败重试间隔 ≥8 s（%s）" % gaps_e)

# S14：step_up（30→60 @30 s）——收敛要快，且不允许失败
ctl_s, tr_s = sim.run(dict(capability=30, capability_fn=WAVES["step_up"]["f"],
                           probe_period_ms=8000, start_k=3), 120)
ch_s = changes(tr_s)
check(ctl_s.switches <= 4, "S14 换档 %d 次（≤4）" % ctl_s.switches)
check(any(t <= 6000 and k == 4 for t, k in ch_s), "S14 30 fps 段 5 s 内到 k=4：%s" % ch_s)
check(any(t >= 30000 and k == 2 for t, k in ch_s), "S14 60 fps 段在台阶后到 k=2：%s" % ch_s)
check(len(trials(ctl_s, 2)) == 0, "S14 没有失败的试验")

# S17：探针量化（350 ms 窗口 -> 2.86 Hz 步长）下的边界波。
# 量化会让 60±2 只剩 60.0 / 57.14 两档，决策在边界上等于掷硬币；这里钉住的是
# "仍然是跟踪/回滚、没有失控"，而不是换档次数（它由波形与格点决定）。
ctl_q, tr_q = sim.run(dict(capability=60, capability_fn=WAVES["wave_edge"]["f"],
                           probe_period_ms=8000, start_k=3, probe_quant=True), 300)
rate_q = ctl_q.switches * 60.0 / 300.0
check(rate_q <= 12.0, "S17 量化探针：%.1f 次/分钟（判据 ≤12）" % rate_q)
justified(ctl_q, "S17")
f_q = trials(ctl_q, 2)
check(all(revert_delay(ctl_q, e) is not None and revert_delay(ctl_q, e) <= 2000
          for e in f_q),
      "S17 量化下失败试验仍 ≤2 s 回滚（%d 次）" % len(f_q))

# S18：复合场景（波形 + 120 s 处场景变重）——两套机制必须能叠加
def _composite(t):
    env = WAVES["wave_slow"]["f"] if t < 120 else (
        lambda u: 45.0 + 5.0 * (WAVES["wave_slow"]["f"](u) - 52.0) / 8.0)
    return env(t)


ctl_c, tr_c = sim.run(dict(capability=52, capability_fn=_composite,
                           probe_period_ms=8000, start_k=3), 240)
ch_c = changes(tr_c)
check(tr_c[-1]["k"] in (3, 4) and ctl_c.switches <= 8,
      "S18 复合场景：终点 k=%d、换档 %d 次（≤8）" % (tr_c[-1]["k"], ctl_c.switches))
check(all(t < 120000 or k >= 3 for t, k in ch_c),
      "S18 变重后不再回到 k=2：%s" % [x for x in ch_c if x[0] >= 120000])

# S19：用户在游戏中把限帧从 60 改到 50 —— 稳态欠供监测必须接住
ctl_l, tr_l = sim.run(dict(capability=60, start_k=3, probe_period_ms=30000,
                           limiter_at=[(120000, 50.0)]), 180)
ch_l = changes(tr_l)
check(any(120000 <= t <= 128000 and k == 3 for t, k in ch_l),
      "S19 限帧降到 50 后 8 s 内回 k=3：%s" % ch_l)
check(at(tr_l, 150000)["k"] == 3 and at(tr_l, 150000)["out"] >= 0.98 * 120.0,
      "S19 之后 k=3 / out=%.1f" % at(tr_l, 150000)["out"])

# S20：探针污染（每 3 次有一次 +20%）——裁决必须回滚，重试跟着探针节奏
ctl_o, tr_o = sim.run(dict(capability=55, limiter=50, start_k=3,
                           probe_period_ms=8000, probe_outlier_every=3), 180)
f_o = trials(ctl_o, 2)
check(len(f_o) == 0, "S20 单次污染被 min(最新,中位) 抑制（%d 次尝试）" % len(f_o))
check(all(revert_delay(ctl_o, e) is not None and revert_delay(ctl_o, e) <= 2000
          for e in f_o), "S20 每次污染都被 ≤2 s 回滚")
check(tr_o[-1]["k"] == 3, "S20 终点仍在 k=3（实际 %d）" % tr_o[-1]["k"])
gaps_o = [b["t"] - a["t"] for a, b in zip(f_o, f_o[1:])]
check(not gaps_o or min(gaps_o) >= 8000, "S20 重试间隔 ≥8 s（%s）" % gaps_o)

# S35：60 fps 限帧下探针在 58.8 门槛附近抖（T4 df_71 的实测：57.3–59.3）。
# 决策值 min(最新, 近3中位) 必须让 k=2 稳定下来；真 55 时必须留在 3。
def _probe_noise(seed, center, n=40):
    import random as _r
    rng = _r.Random(seed)
    return [max(1.0, center + rng.uniform(-1.0, 1.0)) for _ in range(n)]


ctl_n1 = sim.Controller(probe_ttl_ms=45000)
k = 3
for i, pv in enumerate(_probe_noise(11, 59.0, 30)):
    k = ctl_n1.tick(i * 8000, k, None, [(i * 8000, pv)],
                    dict(f_est=40.0 if k == 3 else 59.0, wait=0.5 if k == 3 else 0.05,
                         out_now=120.0))
check(k == 2, "S35 探针 58–60 抖动 -> 最终 k=%d（期望 2，不再 2↔3）" % k)
check(ctl_n1.switches <= 2, "S35 换档 %d 次（≤2）" % ctl_n1.switches)

ctl_n2 = sim.Controller(probe_ttl_ms=45000)
k = 3
for i, pv in enumerate(_probe_noise(12, 52.0, 30)):
    k = ctl_n2.tick(i * 8000, k, None, [(i * 8000, pv)],
                    dict(f_est=40.0, wait=0.5, out_now=120.0))
check(k == 3, "S35 探针 51–53（真 52）-> 保持 k=%d" % k)

# S15：能力掉到网格以下、探针恰好错过（61 s 掉、下次探针 90 s）——稳态欠供监测
# R26：带宽 8-10% 之后，55 会被判成"k=2 仍然可以"（内容 110 = 91.7%），
# 掉到 50（内容 100 = 83%）才越过 0.90 的门。
ctl_u, tr_u = sim.run(dict(capability=62, start_k=3, probe_period_ms=30000,
                           capability_at=[(61000, 50.0)]), 120)
ch_u = changes(tr_u)
check(any(61000 <= t <= 70000 and k == 3 for t, k in ch_u),
      "S15 欠供监测在 10 s 内把 k 拉回 3：%s" % ch_u)
check(at(tr_u, 80000)["k"] == 3 and at(tr_u, 80000)["out"] >= 0.90 * 120.0,
      "S15 之后 k=3、out=%.1f（≥108）" % at(tr_u, 80000)["out"])

# S16：1 s 瞬态不应该触发（3 拍确认的意义）
ctl_t, tr_t = sim.run(dict(capability=62, start_k=3, probe_period_ms=30000,
                           capability_at=[(40000, 55.0), (41000, 62.0)]), 120)
ch_t = changes(tr_t)
check(len(ch_t) == 1 and ch_t[0][1] == 2,
      "S16 1 s 瞬态不触发额外换档：%s" % ch_t)

# ---------------------------------------------------------------- T2c 物理闭环
print("== T2c. 物理闭环（df_sandbox 的 credit/vblank/探针窗口 + R16–R18 控制器） ==")

# S21：欠供归因的三道门（探针窗口 / 消费卡忙 / 单帧成本）必须真的挡住
def _run_guard(**over):
    ctl = sim.Controller(probe_ttl_ms=45000, cap_hold=False)   # 只看欠供路径
    k = 3
    for t in range(0, 9000, 1000):
        m = dict(f_est=25.0, wait=0.05, out_now=75.0)   # k=3、真 25 fps（内容 75）
        m.update(over)
        k = ctl.tick(t, k, None, [(t, 55.0)], m)
    return ctl, k


ctl_g1, k1 = _run_guard(probe_disturbed=True)
check(ctl_g1.f_avail == 0.0 and k1 == 3, "S21 探针窗口内不归因（f_avail=0）")
ctl_g2, _ = _run_guard(consumer_ok=False)
check(ctl_g2.f_avail == 0.0, "S21 消费卡忙不归因（f_avail=0）")
ctl_g3, _ = _run_guard(cost_ok=False)
check(ctl_g3.f_avail == 0.0, "S21 单帧成本超 vblank 不归因（f_avail=0）")
ctl_g4, _ = _run_guard()
check(abs(ctl_g4.f_avail - 25.0) < 0.1, "S21 三道门都放行 -> f_avail=25（对照）")

# S22：kmax 天花板（能力 28 < 30）——只能到 k=4，不能再升
s_k, r_k = ph.run_physical({"f": lambda t: 28.0, "note": "28 fps ceiling"},
                            duration_s=60, probe_period_ms=8000)
check(r_k["k_final"] == 4 and max(k for _t, k in s_k.k_trace) == 4,
      "S22 kmax=4 天花板：k 停在 4（实际 %d）" % r_k["k_final"])

# S23：切档代价有了物理单位（每次 0.5 s）
s_w, r_w = ph.run_physical("wave_slow", duration_s=120, probe_period_ms=8000,
                           switch_cost_ms=500)
check(abs(r_w["disturbed_s"] - 0.5 * r_w["switches"]) < 1e-6,
      "S23 disturbed=%.1fs = 0.5×%d 次换档" % (r_w["disturbed_s"], r_w["switches"]))
check(r_w["disturbed_pct"] < 5.0 and r_w["underfill_pct"] < 6.0,
      "S23 wave_slow：代价 %.1f%%、欠供 %.1f%%" % (r_w["disturbed_pct"], r_w["underfill_pct"]))
check(r_w["gaps"] >= 0, "S23 物理层 reported gaps=%d（探针窗口的真实代价）" % r_w["gaps"])

# S24：决策迟到（每 7 拍跳一次）——仍然收敛、不失控
s_l, r_l = ph.run_physical("wave_slow", duration_s=120, probe_period_ms=8000,
                           drop_every=7)
check(r_l["executed"] < 120 and r_l["switches"] <= 4 and r_l["underfill_pct"] < 8.0,
      "S24 跳过 %d 拍决策：换档 %d、欠供 %.1f%%" %
      (120 - r_l["executed"], r_l["switches"], r_l["underfill_pct"]))

# S25：输出数据缺失（DXGI 冻结）——裁决延长后中止，不写 f_avail
ctl_n = sim.Controller(probe_ttl_ms=45000)
k = 3
for t in range(0, 4000, 1000):
    k = ctl_n.tick(t, k, None, [(0, 60.0)], dict(f_est=40.0, wait=0.45, out_now=120.0))
check(ctl_n.pending is not None, "S25 已登记一次升档（k=3->2）")
for t in (5000, 6000, 7000, 8000):
    # f_est=60 是为了不触发 capped 证据（55 < 0.95×60 会写 f_avail，干扰这条断言）
    k = ctl_n.tick(t, k, None, [(0, 60.0)], dict(f_est=60.0, wait=0.05, out_now=-1.0))
check(ctl_n.pending is None and ctl_n.trial_result == 3,
      "S25 无输出数据：延长一次后中止（trial=%d）" % ctl_n.trial_result)
check(ctl_n.f_avail == 0.0, "S25 无数据期间不产生 f_avail")

# ---------------------------------------------------------------- T2d 压力场景
print("== T2d. 随机游走 / 热漂移 / 多压力叠加 ==")
_rng = random.Random(7)
_walk = []
_v = 55.0
for _ in range(300):
    _v = max(30.0, min(70.0, _v + _rng.gauss(0.0, 1.5)))
    _walk.append(_v)
ctl_rw, tr_rw = sim.run(dict(capability=55, start_k=3, probe_period_ms=8000,
                             capability_fn=lambda t: _walk[min(299, int(t))]), 300)
check(ctl_rw.switches <= 24,
      "S26 随机游走（σ=1.5）：换档 %d 次/300 s（≤24）" % ctl_rw.switches)
check(tr_rw[-1]["k"] in (2, 3), "S26 终点 k=%d" % tr_rw[-1]["k"])

ctl_th, tr_th = sim.run(dict(capability=60, start_k=3, probe_period_ms=8000,
                             capability_fn=lambda t: 60.0 - 15.0 * min(1.0, t / 300.0)),
                        300)
check(tr_th[-1]["k"] == 3 and ctl_th.switches <= 3,
      "S27 热漂移 60→45：终点 k=%d、换档 %d 次" % (tr_th[-1]["k"], ctl_th.switches))

ctl_mx, tr_mx = sim.run(dict(capability=52, start_k=3, probe_period_ms=8000,
                             capability_fn=WAVES["wave_slow"]["f"],
                             limiter_at=[(120000, 50.0)],
                             probe_outlier_every=3), 240)
check(ctl_mx.switches <= 12 and tr_mx[-1]["k"] in (3, 4),
      "S28 波形+改限帧+污染：换档 %d 次、终点 k=%d" % (ctl_mx.switches, tr_mx[-1]["k"]))
check(all(revert_delay(ctl_mx, e) is not None and revert_delay(ctl_mx, e) <= 2000
          for e in trials(ctl_mx, 2)),
      "S28 失败仍全部 ≤2 s 回滚")

# ---------------------------------------------------------------- T2e 跨模型 / 随机
print("== T2e. 跨模型一致 / 随机种子 ==")

# S29：恒定 60 fps —— 理想模型与物理闭环必须给出同一个 k 与同样的"满帧"
ctl_i, tr_i = sim.run(dict(capability=60, start_k=3, probes=[(-1000, 60.0)],
                           first_probe_ms=30000), 120)
s_c, r_c = ph.run_physical({"f": lambda t: 60.0, "note": "constant 60"},
                           duration_s=120, probe_period_ms=8000)
check(tr_i[-1]["k"] == 2 and r_c["k_final"] == 2,
      "S29 恒定 60：理想 k=%d / 物理 k=%d（都应 2）" % (tr_i[-1]["k"], r_c["k_final"]))
check(r_c["underfill_pct"] < 3.0,
      "S29 物理层欠供 %.1f%%（<3%%）" % r_c["underfill_pct"])

# S30：5 个随机种子 —— 任何形状的游走都不许越界/失控
_fuzz_fail = 0
for _seed in range(5):
    _r = random.Random(_seed)
    _v = 55.0
    _vals = []
    for _ in range(180):
        _v = max(28.0, min(72.0, _v + _r.gauss(0.0, 2.0)))
        _vals.append(_v)
    _ctl, _tr = sim.run(dict(capability=55, start_k=3, probe_period_ms=8000,
                             capability_fn=(lambda t, vals=_vals: vals[min(179, int(t))])),
                        180)
    _ks = [x["k"] for x in _tr]
    if not (all(2 <= k <= 4 for k in _ks) and _ctl.switches <= 30):
        _fuzz_fail += 1
check(_fuzz_fail == 0,
      "S30 5 个随机种子：k∈[2,4] 且换档 ≤30（失败 %d）" % _fuzz_fail)

# ---------------------------------------------------------------- T2f P0–P3
print("== T2f. 切档代价 / 消费卡成本 / 探针突发 / 真机回放 ==")

# S31：消费卡成本（物理的 A11 与归因门）
s_c1, r_c1 = ph.run_physical({"f": lambda t: 60.0, "note": "cons 18ms"},
                             duration_s=60, probe_period_ms=8000,
                             start_k=3, cons_a_ms=18.0)
check(r_c1["k_final"] == 3 and r_c1["underfill_pct"] < 2.0,
      "S31 单帧 18 ms：A11 拒绝 k=2（k=%d、欠供 %.1f%%）" %
      (r_c1["k_final"], r_c1["underfill_pct"]))
s_c2, r_c2 = ph.run_physical({"f": lambda t: 60.0, "note": "cons 18ms, k=2"},
                             duration_s=60, probe_period_ms=8000,
                             start_k=2, cons_a_ms=18.0)
check(r_c2["underfill_pct"] > 50.0 and s_c2.ctl.f_avail == 0.0,
      "S31 已在 k=2 且消费卡跟不上：欠供 %.0f%%、但 monitor 不误归因（f_avail=0）" %
      r_c2["underfill_pct"])

# S32：探针追赶突发（释放 credit 后一次 backlog 突发）
s_b, r_b = ph.run_physical("wave_edge", duration_s=120, probe_period_ms=8000)
_ps = r_b["probe_samples"]
check(_ps and max(_ps) > 62.0 and max(_ps) <= 1.15 * 62.0,
      "S32 探针突发：max=%.1f（62 的 ≤15%%）、min=%.1f" % (max(_ps), min(_ps)))
check(r_b["k_final"] in (2, 3), "S32 突发后收敛到 k=%d（2 或 3）" % r_b["k_final"])

# S33：切档代价进入 hold/slip（P0）
s_d0, r_d0 = ph.run_physical("wave_slow", duration_s=120, switch_cost_ms=0)
s_d1, r_d1 = ph.run_physical("wave_slow", duration_s=120, switch_cost_ms=500)
check(r_d1["first_clean_ms"] >= 400 and r_d1["disturbed_batches"] > 0,
      "S33 first_clean=%.0f ms、打散 %d 批" %
      (r_d1["first_clean_ms"], r_d1["disturbed_batches"]))
check(r_d1["slip_per_s"] > r_d0["slip_per_s"],
      "S33 切档代价进入 hold/slip：%.2f > %.2f 次/s" %
      (r_d1["slip_per_s"], r_d0["slip_per_s"]))
check(r_d1["disturbed_pct"] < 5.0, "S33 代价占比 %.1f%%" % r_d1["disturbed_pct"])

# S34：真机回放（合成 windows.jsonl；真实数据用 replay.py <collect_dir>）
with tempfile.TemporaryDirectory() as _td:
    _p = os.path.join(_td, "windows.jsonl")
    with open(_p, "w", encoding="utf-8") as _f:
        for _i in range(60):
            _f.write(json.dumps(dict(t_ms=_i * 1000,
                                     k=(3 if _i < 30 else 2),
                                     K_f_cap_hz=(40.0 if _i < 30 else 60.0),
                                     I_game_ms=(25.0 if _i < 30 else 16.7),
                                     K_bp_wait_us=0)) + "\n")
    _rows = rp.load_rows(_td)
    _rr = rp.replay(_rows, start_k=3)
check(_rr["rows"] == 60 and _rr["final_k"] == 2 and _rr["switches"] == 1,
      "S34 回放 60 行：final k=%d、换档 %d" % (_rr["final_k"], _rr["switches"]))
check(_rr["divergences"] == 0,
      "S34 反事实回放与记录一致（分歧 %d）" % _rr["divergences"])

# ---------------------------------------------------------------- T2g 边界塌陷
print("== T2g. k=2 的边界塌陷（R25）==")
# T4 df_71 实测复现：60 限帧 + probe 58.9 -> k=2 -> 游戏掉进 vsync 半速（30 fps）
# -> 输出 60/120 长达 37 s 无人发现。现在：半速 = 病态，不是能力；退到 k=3 并封印。
# 这一条按真机口径建模：presenter 用重复帧补满 vblank（presents 恒 120），
# 只有"内容速率 k*f"能看出 30x2（0.1.26 就是在这里瞎掉的）。
_c, _tr = sim.run({"capability": 30.0, "dup_presents": True,
                    "probe_period_ms": 8000, "start_k": 2}, duration_s=120)
_ks = [x["k"] for x in _tr]
_half = [e for e in _c.events if e[0] == "half_rate"]
check(not _half, "S37 真 30 fps 不再走 half_rate 特判（已删除）")
check(max(_ks) <= 4, "S37 30 fps 的天花板就是 k=4（max k=%d）" % max(_ks))
check(_ks[-1] == 4 and _ks.count(2) < 20,
      "S37 真 30 fps：很快离开 k=2，落到 k=4（轨迹 %s）" % [x["k"] for x in _tr[-4:]])
check(_c.f_avail and abs(_c.f_avail - 30.0) < 1.0,
      "S37 f_avail = 实测 30（不是折成的 52.8）：%.1f" % (_c.f_avail or 0.0))
check(_c.seal2_until is None, "S37 不再需要封印（0.1.30 起由 rt 修正解决）")
_low = [x["out"] for x in _tr if x["k"] == 2]
check(not _low or min(_low) < 70.0,
      "S37 模型确实复现了半速（k=2 时 out=%.1f）" % (min(_low) if _low else -1.0))
# 对照：capability 58.9 且**没有**半速病态 -> k=2 稳住，无 half_rate 事件。
_c2, _tr2 = sim.run({"capability": 58.9, "probe_period_ms": 8000, "start_k": 3},
                     duration_s=120)
_ks2 = [x["k"] for x in _tr2]
check(_ks2[-1] == 2 and _ks2.count(2) > 100,
      "S38 健康的 58.9 -> 稳定 k=2（%d 拍）" % _ks2.count(2))
check(not [e for e in _c2.events if e[0] == "half_rate"],
      "S38 健康场景不触发 half_rate")
check(min(x["out"] for x in _tr2[-30:]) >= 117.0,
      "S38 输出 >=117（末 30 拍最小 %.1f）" % min(x["out"] for x in _tr2[-30:]))

# S40：封印的解除 —— 用户把游戏限帧抬到 70（探针 69）后，半速的物理前提消失，
# 必须立刻解封并回到 k=2，不能干等 180-600 s。
_c3, _tr3 = sim.run({"capability": 58.9, "half_rate": True, "probe_period_ms": 8000,
                     "start_k": 3, "capability_at": [(60000, 69.0)]}, duration_s=110)
check(_c3.seal2_until is None, "S40 探针 69 之后封印被解除")
check(_tr3[-1]["k"] == 2, "S40 解封后回到 k=2（末拍 k=%d）" % _tr3[-1]["k"])
check(sum(1 for x in _tr3 if x["k"] == 2) > 20,
      "S40 之后大部分时间在 k=2（%d 拍）" % sum(1 for x in _tr3 if x["k"] == 2))

# S41：T4 第六次（0.1.28）的现场 —— k=3、探针仍是旧的 61、游戏掉到 24 fps、
# --df-cap-hold=0。旧行为：f_cap 沿用探针 -> 死区只想 k-1（被封印挡住）-> k 停在 3、
# 内容只有 72/120。现在：欠供证据无条件生效 -> f_cap=24 -> k=4（96/120 是 24 fps 的天花板）。
_c4, _tr4 = sim.run({"capability": 60, "start_k": 3, "probe_period_ms": 30000,
                     "cap_hold": False, "capability_at": [(60000, 24.0)]}, 120)
_k4 = [x["k"] for x in _tr4]
check(_k4[-1] == 4, "S41 24 fps 场景最终 k=4（末拍 %d）" % _k4[-1])
check(min(x["out"] for x in _tr4[-20:]) >= 90.0,
      "S41 末 20 拍内容 >=90（最小 %.1f）" % min(x["out"] for x in _tr4[-20:]))
_bad = [x for x in _tr4 if x["t"] >= 60000 and x["out"] < 90]
check(len(_bad) <= 4,
      "S41 掉档后 <=4 拍（<=4 s）就补上内容（实际 %d 拍）" % len(_bad))

# S42：35 fps 不是"半速病态"（旧判据 f_est<0.70*target 会把它写成 f_avail=52.8）
_c5, _tr5 = sim.run({"capability": 60, "start_k": 2, "probe_period_ms": 30000,
                     "cap_hold": False, "capability_at": [(30000, 35.0)]}, 90)
_ev5 = [e for k, e in _c5.events if k == "half_rate"]
check(not _ev5, "S42 35 fps 不触发 half_rate（%d 条）" % len(_ev5))
check(_tr5[-1]["k"] == 4 and all(abs(e.get("f_avail", 0) - 52.8) > 1 for _k, e in _c5.events),
      "S42 35 fps 按实测率处理（末拍 k=%d）" % _tr5[-1]["k"])

# S43：R28 的分水岭 —— "我们扣住它"≠"游戏慢"。真机 52-59 s：I_game 41.6 ms 里
# 30.1 ms 是我们的 credit/深度门（free ≈ 87 fps）。旧逻辑会把它记成 f_avail=24 并升 k。
_c6, _tr6 = sim.run({"capability": 58.9, "half_rate": True, "dup_presents": True,
                     "probe_period_ms": 8000, "start_k": 2}, duration_s=120)
_lk = [e for e in _c6.events if e[0] == "pacer_lock"]
_hf = [e for e in _c6.events if e[0] == "half_rate"]
check(_lk, "S43 识别为 pacer 锁（pacer_lock=%d 条）" % len(_lk))
check(not _hf, "S43 不误判成 half_rate（%d 条）" % len(_hf))
check(_c6.seal2_until is None and _c6.switches == 0,
      "S43 不改 k、不封印（switches=%d）" % _c6.switches)

# ---------------------------------------------------------------- T2h 探针口径
print("== T2h. 探针口径：中位间隔 vs 端点（R26）==")
# 真机 60 限帧：I_game 16.68 ms（59.9 fps），窗口里第一个间隔被"释放 -> 首次发布"
# 的空档拉长约 8 ms（1 vblank）。端点法把它摊到整个跨度上 -> 58.9；中位间隔免疫 -> 59.9。
_gaps = [16.68] * 21
_gaps[0] += 8.0
_endpoint = 21 * 1000.0 / sum(_gaps)
_med = 1000.0 / sorted(_gaps)[len(_gaps) // 2]
check(abs(_endpoint - 58.9) < 0.35, "S39 端点法复现 58.9（%.2f）" % _endpoint)
check(abs(_med - 59.9) < 0.15, "S39 中位间隔给出 59.9（%.2f）" % _med)
check(_med > _endpoint + 0.8,
      "S39 中位数修正 1.7%% 的系统性低估（Δ=%.2f Hz）" % (_med - _endpoint))

print("== T3. 事件 / 指标契约 ==")
check('dm_event_k_switch(' in met_src and
      all(x in met_src for x in ('"from"', '"to"', '"f_cap"', '"src"',
                                 '"state"', '"f_est"', '"wait"', '"bound_by"')),
      "k_switch 带上 from/to/f_cap/src/state/f_est/wait/bound_by")
check('"kind", "trial"' in met_src and '"result"' in met_src and
      '"out_after"' in met_src and '"f_avail"' in met_src,
      "trial 事件有 result/out_after/f_avail")
check('"kind", "cap_band"' in met_src and '"would"' in met_src and
      '"applied"' in met_src and '"f_lo"' in met_src and '"f_hi"' in met_src,
      "cap_band 事件有 would/applied/f_lo/f_hi")
check(all(x in (met_src + frame_src) for x in ('"K_f_avail_hz"', '"K_trial_result"',
                                               '"K_capped"', '"K_f_lo_hz"', '"K_f_hi_hz"',
                                               '"K_band_would"', '"K_epoch"')),
      "windows.jsonl 的 K_ 指标齐全")
# 012 在 040 之前被 include：新增的 K_ 字段必须放在 140（否则 0.1.22 构建失败）。
check('"K_f_avail_hz"' in frame_src and '"K_underfill"' in frame_src and
      '"K_f_avail_hz"' not in met_src,
      "R16/R17 的 K_ 字段在 140 发（040 的全局在 012 里不可见）")
check("(g_df_f_cap_src == 5) ? 1 : 0" in (met_src + frame_src),
      "K_capped 由 f_cap_src==5 派生（不是另记一个状态）")
check(all(('"%s"' % v) in main_src for v in
          ("capability", "judge_revert", "quality", "beat", "a11", "kcycle", "halfrate")),
      "bound_by 的七个取值都在换档归因里")
check('dm_event_k_switch(static_cast<int>(prev_k)' in main_src and
      'dm_event("epoch"' in main_src,
      "160 确实调用了 k_switch 与 epoch 事件")
check('band=[%.1f,%.1f] capped=%u' in main_src,
      "df state 诊断行带 band/capped")
check('"kind", "decision"' in met_src and '"src"' in met_src,
      "每秒一条的 decision 事件仍带 src（离线可对时间轴）")

print("\n%d checks, %d failure(s)" % (checks, fails))
sys.exit(1 if fails else 0)
