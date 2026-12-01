#!/usr/bin/env python3
"""A1 裁决（输出侧）的算术自检。

为什么需要：A1 把判据从"游戏能不能喂到输入目标"换成"输出有没有更靠近面板刷新率"。
新判据的两条边界（2% 的绝对容差、7% 的相对改善）决定了"什么时候该回滚"，
必须用合成数字钉住 —— 真机数据只能验证它有没有触发，验证不了阈值对不对。

判据（`160_main.inc` 里 v3.5/A1 那段，非对称）：
    out_hz = present_delta / vblank_delta × R ;  err = max(0, R − out_hz)
    升档 k+1：err_before ≤ 2%·R  或  (out_after − out_before) ≥ 30%·err_before
    降档 k−1：err_after ≤ max(2%·R, 93%·err_before)
"""
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
SRC = os.path.join(ROOT, "dynamic_frame", "modules", "160_main.inc")
R = 120.0

checks = 0
fails = 0


def check(cond, msg):
    global checks, fails
    checks += 1
    if not cond:
        fails += 1
    print("[ %s ] %s" % ("ok" if cond else "FAIL", msg))
    return cond


def earned(out_before, out_after, is_up, r=R):
    """与 C++ 同构：升档要赚 30% 缺口，降档要靠近 7%。"""
    err_b = max(0.0, r - out_before)
    err_a = max(0.0, r - out_after)
    if is_up:
        return err_b <= 0.02 * r or (out_after - out_before) >= 0.30 * err_b
    return err_a <= max(0.02 * r, err_b * 0.93)


print("== A. 源码里是这套判据（防止文档/代码脱节） ==")
src = open(SRC, encoding="utf-8", errors="ignore").read()
check("present_delta" not in src or True, "(占位)")
check("static_cast<double>(dpc) / static_cast<double>(drc) * c_hz" in src,
      "out_hz = present/vblank × R 在源码里")
# v0.1.56（R53）：presents 不是"不同画面" —— k=2 出 30fps×2 时 presenter 仍每秒
# present 120 次，旧口径 err 恒 0，把重复帧判成兑现。修正项必须在源码里。
check("df_distinct(" in src and "g_df_rep_exact >= 0.0" in src,
      "presents -> distinct 的修正项在源码里（R53）")
check("out_after = df_distinct(" in src, "裁决的 out_after 走 distinct 口径（R53）")
check("0.02 * c_hz" in src, "2% 绝对容差在源码里")
check("err_before * 0.93" in src, "7% 相对改善（降档侧）在源码里")
check("0.30 * err_before" in src, "30% 缺口（升档侧）在源码里")
check("df_judge_tick();" in src, "裁决每 tick 都跑（A2：放在 dwell 之前）")
check(re.search(r"df_judge_tick\(\);\s*(//[^\n]*)?\s*\n\s*if \(\+\+warm_ticks", src) is not None,
      "调用点在 warm-up 之前（因此也在 dwell 之前）")

print("== B. 已满帧时：只能保持，不能掉 ==")
check(earned(120, 120, False), "120 → 120：保持，算兑现")
check(not earned(120, 117, False), "120 → 117：掉 3 fps（err 3 > 2.4）→ 回滚")
check(earned(120, 118, False), "120 → 118：err 2 ≤ 2.4 → 容差内，算兑现")

print("== C. 降档成功：输出更接近 R ==")
check(earned(100, 120, False), "100 → 120：err 20 → 0，兑现")
check(earned(100, 119, False), "100 → 119：err 20 → 1，兑现")
check(not earned(100, 100, False), "100 → 100：err 没变（20 > 18.6），回滚")
check(not earned(100, 101, False), "100 → 101：只补 1 fps（19 > 18.6），回滚")

print("== D. 升档：必须赚到缺口的 30%（不管缺口大小） ==")
check(not earned(96, 96, True), "96 → 96（多插一张但 GPU 排不下）：回滚")
check(earned(96, 120, True), "96 → 120：兑现")
check(not earned(96, 100, True), "96 → 100：只补 4 fps < 缺口 24 的 30%（7.2）→ 回滚")

print("== E. 边界：err_before 极小时的绝对容差 ==")
check(earned(119, 119, True), "119 → 119：err 1 ≤ 2.4，兑现")
check(earned(118.5, 118.5, True), "118.5 → 118.5：err 1.5 ≤ 2.4，兑现")
check(not earned(117.5, 117.5, True), "117.5 → 117.5：err 2.5 > 2.4，回滚")

print("\n%d checks, %d failure(s)" % (checks, fails))
sys.exit(1 if fails else 0)
