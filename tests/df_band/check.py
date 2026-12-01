#!/usr/bin/env python3
"""A7 死区的算术自检：k 的边界必须"钉住"，不能为 0.5% 的测量噪声换档。

为什么用合成数字：死区是**纯算术**（两条不等式），真机数据只能验证"它有没有生效"，
验证不了"它在边界上该选哪一个"。第六轮 R3 用真机数据抓到了症状（限帧 40 fps 正好是
`120/40 = 3.000`，probe 在 40.02 与 39.84 之间抖 → k 在 15 s 内 3→4→3），
这里把它固化成断言。

两条规则（`160_main.inc` 里 v3.4/A7 那段）：
    上调  k·f < 0.90R   (R26: 8-10% 带宽，见 PLAN_R16 §9)
    下调  (k-1)·f ≥ 0.93R
    之间  保持（这就是死区）

单调性检查：任意固定的 f，从任意起点出发反复应用这条规则，必须收敛到一个固定点，
且固定点与起点无关（这是"不来回振"的充分条件）。
"""
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
SRC = os.path.join(ROOT, "dynamic_frame", "modules", "160_main.inc")

checks = 0
fails = 0


def check(cond, msg):
    global checks, fails
    checks += 1
    if not cond:
        fails += 1
    print("[ %s ] %s" % ("ok" if cond else "FAIL", msg))
    return cond


def band(k, f, R, kmax=4):
    """与 C++ 里那段逐字同构。"""
    kb = k if k >= 2 else 2
    if kb > kmax:
        kb = kmax
    if kb * f < R * 0.90:
        return min(kb + 1, kmax)
    if kb > 2 and (kb - 1) * f >= R * 0.93:
        return kb - 1
    return kb


def settle(f, start, R=120.0, kmax=4):
    k = start
    for _ in range(20):
        nk = band(k, f, R, kmax)
        if nk == k:
            return k
        k = nk
    return k


print("== A. 源码里真的有这两条不等式（防止文档/代码脱节） ==")
src = open(SRC, encoding="utf-8", errors="ignore").read()
# v0.1.19：不等式搬到了 040 的纯函数 df_band_pick()，所以两条来源一起看。
SRC_DEC = os.path.join(ROOT, "dynamic_frame", "modules", "040_cadence.inc")
src_all = src + open(SRC_DEC, encoding="utf-8", errors="ignore").read()
check("c_hz * 0.90" in src_all, "上调条件 `k*f < c_hz*0.90` 在源码里（R26）")
check("c_hz * 0.93" in src_all, "下调条件 `(k-1)*f >= c_hz*0.93` 在源码里（R26）")
check(re.search(r"UINT kb = \(cur >= 2\) \? cur : 2;", src) is not None,
      "死区从当前档出发（cur<2 时按 2 算）")
check("int df_band_pick(" in src_all and "df_band_pick(kb, f_cap, f_cap, c_hz)" in src,
      "决策点调用纯函数（点估计 = 两端相同）")

print("== B. 第六轮 R3 的现场：限帧 40 fps 必须钉在 k=3 ==")
for f in (40.02, 39.84, 40.0, 39.5, 40.5):
    check(settle(f, 3) == 3 and settle(f, 4) == 3,
          "f=%.2f -> k=3（从 3 与从 4 出发都收敛到 3）" % f)

print("== C. 正常档位仍然跟着闭式解走 ==")
for f, want in ((58.0, 2), (50.0, 3), (45.0, 3), (35.0, 4), (30.0, 4), (25.0, 4), (60.0, 2)):
    got = settle(f, 2)
    check(got == want, "f=%.0f -> k=%d（期望 %d）" % (f, got, want))

print("== D. 固定点与起点无关（= 不来回振） ==")
for f in (25, 30, 35, 39.9, 40.0, 40.1, 45, 50, 56, 60, 62):
    got = {settle(f, s) for s in (2, 3, 4)}
    check(len(got) == 1, "f=%5.1f 从 2/3/4 出发都收敛到 k=%d" % (f, got.pop()))

print("== E. 边界附近来回扫，k 不应变两次以上 ==")
seq = [settle(f, 3) for f in (39.0, 39.5, 39.9, 40.0, 40.1, 40.5, 41.0)]
check(len(set(seq)) == 1, "39.0..41.0 全部是 k=3：%s" % seq)

print("== F. 升档的 GPU 忙时闸门（A18b） ==")
def gpu_allows(busy, k, k_new, limit=0.95):
    return not (busy > 0.0 and busy * (float(k_new) / float(k)) > limit)

check(gpu_allows(0.60, 3, 4), "本机 busy=60%%：3->4 只要 80%% -> 放行（不该误拦）")
check(gpu_allows(0.70, 3, 4), "busy=70%% -> 93.3%% < 95%% -> 放行")
check(not gpu_allows(0.75, 3, 4), "busy=75%% -> 100%% > 95%% -> 拒绝")
check(not gpu_allows(0.80, 3, 4), "busy=80%% -> 106.7%% -> 拒绝")
check(gpu_allows(0.0, 3, 4), "没有忙时数据（0）-> 不拦（不凭坏数据挡决策）")

print("== G. A18b / A17d 的源码结构 ==")
check("g_rs_cons_busy * (static_cast<double>(k_new) / static_cast<double>(kb)) > 0.95" in src,
      "升档闸门在源码里（busy x k_new/kb > 0.95）")
check("late_ms" in src, "late_ms 字段在源码里（A17d）")

print("\n%d checks, %d failure(s)" % (checks, fails))
sys.exit(1 if fails else 0)
