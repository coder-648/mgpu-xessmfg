#!/usr/bin/env python3
"""df_smooth.py 的自检：用合成 trace 钉住"什么算 slip / same / hitch / 换档"。

为什么用合成数据：这些分类是**算术定义**，真机数据只能校核不能当答案。
真机里 slip 与 hitch 混在一起、k 还会中途变，看不出是分类错还是画面真的不稳。

三条锚点：
  A. 完美 paced：Δref ≡ k·m ⇒ slip 0，PASS
  B. 每 10 批晚一个刷新（late）⇒ slip = 批率/10，且 hitch = 0
  C. 每 50 批多占 5 个刷新（stall）⇒ hitch 计数，且归入 stall 而不是 late
  D. 隔批 Δref=0（超供：两批挤同一个刷新）⇒ same，且 perfect 约 50%，FAIL
  E. 文件里 k 变化 ⇒ 分成两组，且相位不跨组混算
  F. 没有 vblank 计数器 ⇒ 明确报 no vblank counter（退出码 2）
"""
import importlib.util
import math
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
TOOL = os.path.join(ROOT, "dynamic_frame", "scripts", "df_smooth.py")

_spec = importlib.util.spec_from_file_location("df_smooth", TOOL)
sm = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(sm)

checks = 0
fails = 0


def check(cond, msg):
    global checks, fails
    checks += 1
    if not cond:
        fails += 1
    print("[ %s ] %s" % ("ok" if cond else "FAIL", msg))
    return cond


def near(a, b, tol=1e-6):
    return abs(a - b) <= tol


def make(n, k=3, batch_ms=25.0, delta=lambda i: None, phase=0.25):
    """合成一个连续段：sync_refresh 按 delta(i) 递增（默认正好 k）。"""
    rows = []
    ref = 1000
    for i in range(n):
        if i > 0:
            ref += k if delta(i) is None else delta(i)
        rows.append({"sync_refresh": ref, "sync_qpc_ms": 1000.0 + i * batch_ms,
                     "t_ms": 1000.0 + i * batch_ms - 1.3, "k": k, "m": 1,
                     "emitted": k, "phase": phase, "out_vb": float(k)})
    return rows


def one(rows, **kw):
    segs = sm.segments(rows, 1.0)
    out = []
    for s in segs:
        out += sm.analyse_segment(s)
    return out


print("== A. 完美 paced ==")
r = one(make(200))
check(len(r) == 1 and r[0]["batches"] == 199, "一个 (k,m) 组，199 个样本（n-1 个间隔）")
check(near(r[0]["slip_per_s"], 0.0), "slip = 0")
check(sm.verdict(r[0]) == "PASS", "判定 PASS")

print("== B. 每 10 批晚一个刷新 ==")
r = one(make(200, delta=lambda i: 4 if i % 10 == 0 else None))
s = r[0]
dur = s["seconds"]
n_late = len([i for i in range(1, 200) if i % 10 == 0])          # 19 个间隔被 +1
check(near(s["late_per_s"], n_late / dur, 1e-9), "late/s = %d 次 / %.3fs" % (n_late, dur))
check(near(s["slip_per_s"], s["late_per_s"]), "slip 全部来自 late")
check(near(s["hitch_per_s"], 0.0), "hitch = 0（晚 1 个刷新不是卡顿）")
check(sm.verdict(s) == "FAIL", "判定 FAIL（10% 的批次错相位，人眼看得见）")

print("== C. 每 50 批多占 5 个刷新（stall） ==")
r = one(make(200, delta=lambda i: 8 if i % 50 == 0 else None))
s = r[0]
check(near(s["hitch_per_s"], 3.0 / s["seconds"], 1e-9), "hitch/s = 3 次 / %.3fs" % s["seconds"])
check(near(s["late_per_s"], 0.0), "stall 不被误记成 late")

print("== D. 隔批同刷新（超供） ==")
r = one(make(200, delta=lambda i: 0 if i % 2 == 0 else 6))
s = r[0]
n_same = len([i for i in range(1, 200) if i % 2 == 0])           # 99 个间隔为 0
check(near(s["perfect_pct"], 0.0, 1e-9), "perfect = 0（交替 0/6，没有一个正好 k）")
check(near(s["same_vblank_per_s"], n_same / s["seconds"], 1e-9), "same/s = %d 次" % n_same)
check(sm.verdict(s) == "FAIL", "判定 FAIL（两批挤一个刷新 = 有一批没上屏）")

print("== E. k 中途变化 ==")
a = make(100, k=3)
b = make(100, k=4)
base_ref, base_ms = a[-1]["sync_refresh"], a[-1]["sync_qpc_ms"]
dref = base_ref - b[0]["sync_refresh"] + 4        # 先算偏移，再循环（否则 b[0] 自己会被改）
dms = base_ms - b[0]["sync_qpc_ms"] + 25.0
for row in b:                                   # 精确接上：下一批正好再占 4 个刷新
    row["sync_refresh"] += dref
    row["sync_qpc_ms"] += dms
    row["t_ms"] += dms                           # lead 必须保持在同一量级（否则被判 stale）
r = one(a + b)
ks = sorted(x["k"] for x in r)
check(ks == [3, 4], "分成 k=3 / k=4 两组（相位不跨组混算）：%s" % ks)
check(all(near(x["slip_per_s"], 0.0) for x in r), "两段各自 slip = 0")

print("== F. 没有 vblank 计数器 ==")
bad = [{"sync_refresh": 0, "sync_qpc_ms": 0.0, "t_ms": 0.0, "k": 3, "m": 1} for _ in range(80)]
res = sm.report("C:/x/logs/collect_1/metrics/1/frames.jsonl", bad, len(bad), 50, 1.0)
check(res == [], "report 返回空，不产生假数据")

print("== G. 显示侧计数器冻结（旧 build 真踩到过：4.9 s 同值） ==")
rows = make(200)
for i in range(80, 120):                     # 40 批的 sync 计数器不前进（qpc 与 refresh 一起冻）
    rows[i]["sync_qpc_ms"] = rows[79]["sync_qpc_ms"]
    rows[i]["sync_refresh"] = rows[79]["sync_refresh"]
r = one(rows)[0]
check(r["stale_pct"] > 5.0, "冻结段被判 stale：%.1f%%" % r["stale_pct"])
check(sm.verdict(r) == "INVALID", "判定 INVALID（不判平滑度，也不误报 same/超供）")
check(r["same_vblank_per_s"] == 0.0, "冻结不再被误记成 same vblank")

print("== H. lead 大但计数在前进（presenter 的异步 present，不是冻结） ==")
rows = make(200)
for i in range(1, 200):                      # sync 比 t 早 20 ms：本架构下的正常散布
    rows[i]["sync_qpc_ms"] -= 20.0
r = one(rows)[0]
check(r["stale_pct"] < 5.0, "不因 lead 大而被判 stale：%.1f%%" % r["stale_pct"])
check(near(r["slip_per_s"], 0.0), "Δref 仍然全部正确，slip = 0")

print("\n%d checks, %d failure(s)" % (checks, fails))
sys.exit(1 if fails else 0)
