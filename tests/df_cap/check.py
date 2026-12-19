#!/usr/bin/env python3
"""v0.1.114：清理后的结构契约（钉住"删掉的东西不许悄悄回来"）。

背景：0.1.99–0.1.113 的决策模块同时存在 6 套输入估计器和 2 个旋钮（状态机 + AIMD +
死区 + k-pin + 能力区间 + 精确核），互相覆盖、无法预测。0.1.114 收敛成**一个核**：

    输入：DfSync::cap 的自由样本（credit 未绑定的帧）p50 + 样本数
    规则：df_exact_pick -> df_cap_gear_pick（非对称迟滞）
    观测：每 15–20 s 放开 credit 500 ms（纯计时器，不读数）

本测试只做三件事：
  T0 结构：核在 040、调用在 160、**已删除的符号一个都不许出现**
  T1 顺序：actuator 写盘必须在 pin/apply 之后（D1 回归）
  T2 契约：metrics 里保留 K_cap_*，删掉的字段不再出现
"""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
MODS = os.path.join(ROOT, "dynamic_frame", "modules")

checks = 0
fails = 0


def check(cond, msg):
    global checks, fails
    checks += 1
    if not cond:
        fails += 1
    print("[ %s ] %s" % ("ok" if cond else "FAIL", msg))


def read(name):
    return open(os.path.join(MODS, name), encoding="utf-8", errors="ignore").read()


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


cad = read("040_cadence.inc")
main = read("160_main.inc")
frame = read("140_frame.inc")

print("== T0. 只有一个决策核（v0.1.160：040 的 df_k_from_w，160 只调用） ==")
for sym in ("static inline double df_k_budget_ms",
            "static inline UINT df_k_from_w"):
    check(sym in cad, "040 里有 %s" % sym)

check("// ================= v0.1.148：MEASURE -> DECIDE -> RUN" in main,
      "160 用三态机（MEASURE / RUN / 1X）")
check("df_k_from_w(" in main and "df_k_budget_ms(" in main,
      "160 调用 040 的唯一决策式（不再自己写一份）")
check("s_fifo" not in main and "df_k_mode(" not in main,
      "v0.1.143：FIFO 众数已删除（事件化决策不再投票）")
check("hold-up" not in main and "up-wait" not in main and "hold-down" not in main,
      "v0.1.146：事件之间**不换档**（无逃脱；重场景交给 VRR）")
check("df_out_min_dn" not in main and "df_out_min_dn" not in cad,
      "v0.1.160：双向滞回（out_min_dn）已删除 —— 只有一个边界")
check("enum { kRun = 0, kMeasure = 1, kState1x = 2 }" in main and
      "df_k_from_w(w_med, c_hz, g_df_out_min, 2u, kkmax)" in main,
      "k = df_k_from_w(w, C, out_min)：判据只读 w", )
check("enum { kRun = 0, kMeasure = 1, kState1x = 2 }" in main,
      "v0.1.148：三态枚举（RUN / MEASURE / 1X）")
check("g_df_state = static_cast<uint32_t>(s_phase)" in main and
      "g_df_sync->pace.state           = g_df_pub_state" in main and
      "g_df_sync->pace.k               = g_df_pub_k" in main,
      "v0.1.173：时态与档位同一次发布（gen 双读保护）")
check("s_meas_ms" in main and "meas_stable" in main and "meas_timeout" in main,
      "v0.1.148：MEASURE 退出 = 游戏帧率稳定（<5% 极差）或 8 s 超时")
check("df_free_window_active" not in main and "s_free_armed" not in main and
      "s_free_tries" not in main and "w_trust" not in main,
      "v0.1.148：自由窗计时器 / wait 判据 / 3 次重试全部删除")
check("PROBE" not in main and "sat_gpu" not in main,
      "v0.1.145：探针/饱和判定已删除")
check("f_del" not in frame, "140 不参与决策（只上报）")

print("== T0b. 已删除的估计器/旋钮不许回来 ==")
gone_cad = ["DfCapPick", "df_pick_f_cap", "df_band_pick", "df_band_apply",
            "DfAimdOut", "df_aimd_pick", "df_k_pin_pick", "df_pub_ring_median_hz",
            "DfGearRange", "df_cap_gear_range", "df_gear_pick", "df_cap_src_name",
            "g_df_capped_ticks", "g_df_underfill_ticks", "g_df_f_avail_hz",
            "g_df_supervisor", "g_df_aimd_low", "g_df_cap_hold",
            "g_df_cap_band", "g_df_kcycle_a", "g_df_f_cap_hz", "g_df_f_cap_src",
            "g_df_intent_est_hz", "g_df_in_ceiling", "g_df_quality_min",
            "g_df_beat_max", "g_df_pbe_max", "kDfKLegacy",
            # v0.1.134：决策核的旧实现（0.1.128 起就没有调用点，但一直被测试校验）
            "static inline UINT df_gear_round",
            "struct DfExactOut",
            "static inline DfExactOut df_exact_pick",
            "static inline UINT df_cap_gear_pick",
            # v0.1.134：只写不读 / 从不置位（断言声明形式，注释里可以提到名字）
            "static ULONGLONG g_df_seal2_until_ms",
            "static uint32_t  g_df_k_pin_holds",
            "static double    g_df_k_pin_band",
            "static bool      g_df_k_round"]
for sym in gone_cad:
    check(sym not in cad, "040 不再有 %s" % sym)

gone_main = ["df_pick_f_cap", "df_band_pick", "df_aimd_pick", "df_k_pin_pick",
             "df_cap_src_name", "probe_decide_value", "probe_f_free",
             "probe_hist", "probe_fresh", "s_pending", "df_judge_tick",
             "why_aimd", "k_is_revert", "s_revert_to", "k_band", "k_closed",
             "--df-cap-hold", "--df-cap-band", "--df-supervisor",
             "--df-aimd-low", "--df-k-mode", "--df-underfill-guard"]
for sym in gone_main:
    check(sym not in main, "160 不再有 %s" % sym)

print("== T0c. 探针已整体删除（0.1.137：决策只读 w，不需要无节流窗口） ==")
check("probe_until" not in main and "probe_due" not in main and
      "headroom_big" not in main,
      "没有探针窗口 / 调度")
check("df_qpc_us_between" not in main and "df_pub_ring_median" not in main,
      "没有探针测量代码（端点/中位数）")
check("--df-probe is retired" in main,
      "--df-probe 仍被识别但只提示已退役")
check("cap.free_hz_x100" not in main and "cap.free_n" not in main,
      "协议里的自由速率字段不再被读")

print("== T1. actuator 顺序（D1 回归） ==")
# v0.1.120/0.1.134：决策块在 actuator 写盘之前，写盘用的是本拍最终生效的 k。
# v0.1.160：唯一的决策式在 DECIDE 分支里，执行块只夹取 + 跳档。
i_dec = main.index("df_k_from_w(w_med, c_hz, g_df_out_min, 2u, kkmax)")
i_apply = main.index("fg_set_interp(k - 1", i_dec)
i_write = main.index("g_ctl->df_k = ", i_dec)
check(i_dec < i_apply < i_write,
      "决策 -> apply -> df_k 写盘（%d < %d < %d）" % (i_dec, i_apply, i_write))
check("trial-down" not in main and "underfill" not in main,
      "没有第二个凭据：试降 / 输出欠供升档都已删除（0.1.137）")
check("big_jump" not in main and "s_w_by_k" not in main,
      "v0.1.160：软/硬 reset 分支与每档 w 表都已删除（reset 一律重型）")
check("pace.in_flight_max" not in main and "g_df_headroom" not in main,
      "v0.1.160：无第二个限速者（Little 定律 / headroom 已删除）")

print("== T2. 指标契约 ==")
for f in ("K_cap_lo_hz", "K_cap_hi_hz",
          "K_cap_bind", "K_cap_busy_ms", "K_cap_period_ms",
          "K_cap_wait_pct", "K_cap_samples", "K_cap_gen",
          # v0.1.134：决策核自身的可观测性
          "K_df_c_ms", "K_df_k_opt", "K_df_shift", "K_df_batch_ms",
          "K_df_out_min", "K_df_out_hz"):
    check(f in frame, "windows.jsonl 有 %s" % f)
for f in ("K_f_avail_hz", "K_trial_result", "K_band_would", "K_underfill",
          "K_probe_age_s", "K_f_cap_age_ms", "K_intent_est_hz",
          "K_k_pin", "K_k_pin_holds", "K_k_pin_band",
          "K_cap_free_hz", "K_cap_free_n", "K_cap_free_age_ms", "K_df_free_ms"):
    check(f not in frame, "windows.jsonl 不再有 %s" % f)

print("== T3. 括号配平 ==")
for name, src in (("040", cad), ("140", frame), ("160", main)):
    o, c = braces(src)
    check(o == c, "%s: { } 配平（%d/%d）" % (name, o, c))

print("\n%d checks, %d failure(s)" % (checks, fails))
sys.exit(1 if fails else 0)
