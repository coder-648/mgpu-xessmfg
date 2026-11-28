#!/usr/bin/env python3
"""df_solver.py 的自检：清装决策模型的三条锚点 + 边界 + 回放。

为什么这些用合成数字：模型本身就是纯算术（§2.1 的 ①②③④⑤⑥ + §2.5.1 的平滑
充要条件），真机数据只用来**校核**，不能拿来当答案。三条锚点直接取自
DESIGN_CLEAN_SLATE §2.5 的实测表（df_18 / df_09 / df_13 重场景），所以跑绿就说明
"如果按新模型，历史那几组会选哪个 k"是可复算的，而不是讲故事。
"""
import importlib.util
import json
import os
import shutil
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
TOOL = os.path.join(ROOT, "dynamic_frame", "scripts", "df_solver.py")

_spec = importlib.util.spec_from_file_location("df_solver", TOOL)
solver = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(solver)

checks = 0
fails = 0


def check(cond, msg):
    global checks, fails
    checks += 1
    if not cond:
        fails += 1
    print("[ %s ] %s" % ("ok" if cond else "FAIL", msg))
    return cond


def near(a, b, tol=1e-3):
    return abs(a - b) <= tol


print("== A. §2.5 的三条实测锚点 ==")
# A1 df_18：probe 41.5 fps，c_in 24.10 ms -> k=3（40 ≤ 41.5），k=2 需要 60 > 41.5
d = solver.solve(24.10, f_cpu_hz=41.5)
check(d.smooth and d.k == 3, "A1 df_18 -> k=3（L_r=%.3f）" % d.l_r)
check(near(d.l_r, 0.964), "A1 L_r = 24.10*40/1000 = 0.964（实测值）")
rows = {r["k"]: r for r in d.rows}
check(not rows[2]["ok"] and "supply" in rows[2]["why"],
      "A1 k=2 因供给被否：%s" % rows[2]["why"])
check(near(rows[2]["l_r"], 1.446), "A1 k=2 的 L_r 同时超限（1.446，§2.5 表）")
check(rows[4]["ok"] and near(rows[4]["l_r"], 0.723), "A1 k=4 可行，L_r=0.723")

# A2 同一组数字，另一种取舍：max_margin
d2 = solver.solve(24.10, f_cpu_hz=41.5, tie_break="max_margin")
check(d2.k == 4 and near(d2.l_r, 0.723), "A2 tie=max_margin -> k=4（§2.5 的验算口径）")
check(d2.smooth and near(d2.f_render, 30.0), "A2 仍是 120 Hz 平滑输出（f=30，每 vblank 一帧）")

# A3 df_09：probe 61.0 fps，c_in 16.39 -> k=2（60 ≤ 61），L_r=0.983
d3 = solver.solve(16.39, f_cpu_hz=61.0)
check(d3.k == 2 and near(d3.l_r, 0.983), "A3 df_09 -> k=2，L_r=0.983")
check(d3.l_r < 1.0, "A3 98.3% 的负载必须被判可行（§2.5 结论 2：常数余量是错的）")

# A4 df_13 重场景：probe 24.3 fps，c_in 41.15 -> 120 Hz 无解
d4 = solver.solve(41.15, f_cpu_hz=24.3)
check(not d4.smooth and not d4.feasible, "A4 重场景在 120 Hz 上判无解（诚实报出）")
check(near(d4.c_hz, 97.2, 0.05), "A4 内容速率上限 = 4*24.3 = 97.2 Hz（实测 97）")
check(near(d4.repeats_hz, 22.8, 0.05), "A4 每秒 22.8 个 vblank 没有新帧")
check("24.3" in d4.reason and "97" in d4.reason, "A4 reason 里带上了两个数")

print("\n== B. 供给边界（f_cpu 与 k 的关系是分段常数，不能有死区）==")
for f_cpu, want in ((61.0, 2), (60.0, 2), (59.99, 3), (40.0, 3), (39.99, 4),
                    (30.0, 4), (29.99, 0)):
    d = solver.solve(8.0, f_cpu_hz=f_cpu)
    got = d.k if d.smooth else 0
    check(got == want, "B f_cpu=%.2f -> k=%s（期望 %s）" % (f_cpu, got or "无解", want or "无解"))

print("\n== C. 渲染卡边界（L_r = 1 是可行边界，不是 0.95）==")
# c_in=25, k=3 -> L_r = 1.000
check(solver.solve(25.0, f_cpu_hz=60).k == 3, "C c_in=25.0：k=2 的 L_r=1.5 不可行，k=3 的 1.000 可行")
check(solver.solve(25.01, f_cpu_hz=60).k == 4, "C c_in=25.01：k=3 超 1.000 一丁点 -> 落到 k=4")
d = solver.solve(25.0, f_cpu_hz=60, l_max=0.95)
check(d.k == 4, "C l_max=0.95 时 k=3（1.000）被否 -> k=4（0.750）")

print("\n== D. 消费卡边界（每个输出必须装进一个 vblank，A11）==")
d = solver.solve(8.0, f_cpu_hz=60, c_out_ms=9.0)
check(not d.smooth, "D c_out=9.0 ms > 8.33 ms 一个 vblank -> 120 Hz 无解")
check(near(d.l_c, 1.08), "D L_c=1.08 被报出来")
check("c_out" in d.reason, "D reason 指向消费卡（不是渲染卡）")
check(solver.solve(8.0, f_cpu_hz=60, c_out_ms=8.33).smooth, "D c_out=8.33 ms 正好装得下 -> 可行")

print("\n== E. k 上限（--df-quality-cap）==")
d = solver.solve(8.0, f_cpu_hz=50, k_max=2)
check(not d.smooth and d.k == 2, "E k_max=2 且 f_cpu=50 -> 无平滑解")
check(near(d.c_hz, 100.0), "E 内容速率上限 2*50 = 100 Hz")
check(near(d.repeats_hz, 20.0), "E 每秒 20 个 vblank 没有新帧")
check(solver.solve(8.0, f_cpu_hz=60, k_max=2).k == 2, "E k_max=2 且 f_cpu=60 -> k=2 可行")

print("\n== F. free 模式（不节流，§2.8.1 ⑦ beat 约束）==")
d = solver.solve(8.0, f_cpu_hz=59.0, mode="free", beat_max_hz=2.0)
check(d.smooth and d.k == 2 and near(d.beat_hz, 2.0), "F f=59、beat_max=2 -> k=2 可行（beat 2.0）")
check(near(d.f_render, 59.0), "F free 模式下输入不被钉住（f_render = f_cpu）")
check(near(d.repeats_hz, 2.0), "F 缺口 2 Hz 按 vblank 算进 repeats（每秒 2 个 vblank 没有新帧）")
d = solver.solve(8.0, f_cpu_hz=57.0, mode="free", beat_max_hz=2.0)
check(not d.smooth and d.k == 2, "F f=57、beat_max=2 -> 无解，最近的是 k=2")
check(near(d.beat_hz, 6.0), "F beat = |2*57-120| = 6.0 Hz（可见区）")

# 「原始帧优先」策略：50 fps 输入、只允许 2x -> 100 Hz 输出。这就是 06:06 那组的配置。
d = solver.solve(7.42, f_cpu_hz=50.0, k_max=2, mode="free", beat_max_hz=20.0)
check(d.smooth and d.k == 2 and near(d.repeats_hz, 20.0),
      "F 原始帧优先：f=50、k=2 -> C=100 Hz，每秒 20 个 vblank 没有新帧（= 06:06 实测 749 alt/1k 的那件事）")
d = solver.solve(7.42, f_cpu_hz=50.0, k_max=4, mode="free", beat_max_hz=2.0)
check(not d.smooth, "F 同一组数据、beat_max=2 -> 无解（必须节流到 k=3 才能平滑）")

print("\n== F2. VRR 世界（面板跟随 C，满帧约束消失）==")
# f=50：pin 模式要 k=3（节流到 40）；VRR 模式 k=2 且不节流（C=100）。
d_pin = solver.solve(9.14, f_cpu_hz=50.0, k_max=4)
d_vrr = solver.solve(9.14, f_cpu_hz=50.0, k_max=4, vrr=True)
check(d_pin.k == 3 and near(d_pin.f_render, 40.0), "F2 固定刷新：k=3，输入被压到 40")
check(d_vrr.k == 2 and d_vrr.smooth and near(d_vrr.c_hz, 100.0),
      "F2 VRR：k=2、输入 50 原样保留、C=100 Hz（= 用户要的\"最多原始帧 + 最低倍率\"）")
check(d_vrr.repeats_hz == 0.0 and d_vrr.beat_hz == 0.0,
      "F2 VRR 下没有\"没有新帧的 vblank\"，也没有 beat")
d = solver.solve(9.14, f_cpu_hz=30.0, k_max=4, vrr=True)
check(d.k == 2 and near(d.c_hz, 60.0),
      "F2 VRR 下 f=30 也是 k=2（C=60）—— 倍率优先，不为了凑 120 而插 3 张")
d = solver.solve(9.14, f_cpu_hz=70.0, k_max=4, vrr=True)
check(not d.smooth and "节流" in d.reason,
      "F2 VRR 下 f=70：k=2 就是 140 Hz > 120，必须节流到 60 或接受撕裂")

print("\n== F3. 新旧规则等价性（第 2 步的安全网）==")
# 旧规则（第五轮前）：k = ceil(R/f_cpu)，只看 f_cpu。新规则（闭式）：同一件事 + 渲染卡容量。
# 所以凡是 GPU 不成为约束的地方，两者必须给出完全相同的 k —— 这就是"换实现不换行为"。
bad = []
f = 25.0
while f <= 70.0:
    old = solver.legacy_k(8.0, f)          # c_in=8ms -> 125 Hz，不约束
    new = solver.solve(8.0, f_cpu_hz=f).k
    if old != new:
        bad.append((f, old, new))
    f += 0.5
check(not bad, "F3 f_cpu 25..70（c_in=8ms，GPU 不约束）：新旧规则 91 个采样点全部相同（%s）" % (bad[:4] or "无"))

# GPU 成为约束时，新规则只会更保守（k 更大），不会更激进
old = solver.legacy_k(30.0, 60.0)          # 旧：ceil(120/60)=2
new = solver.solve(30.0, f_cpu_hz=60.0).k  # 新：c_in=30ms -> 33 Hz，k=4
check(old == 2 and new == 4, "F3 c_in=30ms 时旧规则仍选 k=2（L_r=1.8 过载），新规则选 k=4")
d = solver.solve(30.0, f_cpu_hz=60.0)
check(d.feasible and d.k == 4 and near(d.l_r, 0.90),
      "F3 该情形新规则落到 k=4、L_r=0.90（旧规则会在 180% 负载上跑）")
d = solver.solve(40.0, f_cpu_hz=60.0)
check(not d.feasible and near(d.c_hz, 100.0),
      "F3 c_in=40ms 时才真的无解：报上限 %.0f Hz 而不是硬跑" % d.c_hz)

# f_cpu 未知时旧规则返回 None（→ 保持，不churn），新规则在有 f_cpu 时不受影响
check(solver.legacy_k(9.0, None) is None, "F3 f_cpu 未知时旧规则无解（调用方保持当前 k）")

print("\n== F4. k=1（关掉帧生成）的新工作点 ==")
# AMD FI 文档：f 超过半刷新率时 FG 会把游戏压到半刷新率；f >= R 时插帧没有任何收益。
d = solver.solve(6.0, f_cpu_hz=130.0)
check(d.k == 2 and not d.fg_off,
      "F4 默认（allow_1x=False）：f=130 仍走 k=2（把游戏压到 60 + 插 60 张假帧）")
d = solver.solve(6.0, f_cpu_hz=130.0, allow_1x=True)
check(d.k == 1 and d.fg_off and near(d.f_render, 120.0),
      "F4 allow_1x：f=130 -> k=1（FG 关、直接 120 fps 输出、不插帧）")
check(near(d.l_r, 6.0 * 120 / 1000.0),
      "F4 该解的 L_r 用 f=120 算（6.0 ms -> 0.72）")
check(solver.solve(6.0, f_cpu_hz=100.0, allow_1x=True).k == 2,
      "F4 f=100 < R：仍然 k=2（1x 只能给到 100 Hz，不满足 C=R）")
d = solver.solve(9.0, f_cpu_hz=130.0, allow_1x=True)
check(d.k == 2 and not d.fg_off,
      "F4 c_in=9ms 时 1x 不可行（L_r=1.08）：退回 k=2，不会硬跑 120")

print("\n== G. 单调性（扫参数不允许出现回跳）==")
prev = 0
mono = True
c = 5.0
while c <= 40.0:
    k = solver.solve(c, f_cpu_hz=65.0).k
    if k < prev:
        mono = False
    prev = k
    c += 0.25
check(mono, "G c_in 5..40 递增时 k 单调不减")
prev = 5
mono = True
f = 25.0
while f <= 65.0:
    k = solver.solve(8.0, f_cpu_hz=f).k if solver.solve(8.0, f_cpu_hz=f).smooth else 5
    if k > prev:
        mono = False
    prev = k
    f += 0.25
check(mono, "G f_cpu 25..65 递增时 k 单调不增")

print("\n== H. 不变量（平滑时必须是 120 Hz 且每个 vblank 一帧）==")
bad = []
for c_in in (6.0, 9.0, 12.0, 16.4, 20.0, 24.1):
    for f_cpu in (30.0, 40.0, 55.0, 60.0, 61.0):
        d = solver.solve(c_in, f_cpu_hz=f_cpu)
        if d.smooth:
            if not near(d.c_hz, 120.0) or not near(d.f_render * d.k, 120.0):
                bad.append((c_in, f_cpu, d.k))
            if d.l_r > 1.0 + 1e-9:
                bad.append((c_in, f_cpu, "L_r>1"))
check(not bad, "H 30 个组合里没有违反 C=120 / k*f=120 / L_r<=1 的解（%s）" % (bad or "无"))
check(solver.solve(8.0, f_cpu_hz=60).__dict__ == solver.solve(8.0, f_cpu_hz=60).__dict__,
      "H 同一个输入两次求解结果完全相同（纯函数）")
d = solver.solve(8.0, f_cpu_hz=60, refresh_hz=60.0)
check(d.k == 2 and near(d.f_render, 30.0), "H 面板 60 Hz -> k=2 且输入 30 fps（C 跟着面板走）")

print("\n== I. 回放（合成 metrics 目录）==")
tmp = tempfile.mkdtemp(prefix="df_solver_")
try:
    d1 = os.path.join(tmp, "20260101-000000")
    os.makedirs(d1)
    with open(os.path.join(d1, "run.json"), "w") as f:
        json.dump({"args": "--mode 4x --df-presenter",
                   "env": {"refresh_hz": 120.0}, "config": {"k_max": 4}}, f)
    with open(os.path.join(d1, "windows.jsonl"), "w") as f:
        for i in range(10):
            f.write(json.dumps({"t_ms": i * 333, "k": 3, "M1_batches": 40,
                                "R6_c_in_ms": 9.0, "P_total_ms": 4.5,
                                "I_game_ms": 25.0}) + "\n")
    r = solver.replay(d1)
    check(r.get("k_actual") == 3 and near(r["c_in_ms"], 9.0), "I 从窗口里读到 k=3、c_in=9.0")
    check(near(r["c_out_ms"], 1.5) and "upper bound" in r["c_out_src"],
          "I 只有 P_total 时退回上界口径（4.5/3 = 1.5 ms，明确标 upper bound）")
    check(r["f_cpu_hz"] is None and "unknown" in r["f_cpu_src"],
          "I 没有 probe 时 f_cpu 记为 unknown（不猜）")
    check(r["verdict"] == "differs" and r["solver"]["k"] == 2,
          "I 没有 f_cpu 时求解器会选 k=2（正是 §7.6 那个 116 vs 58 的坑）")
    r = solver.replay(d1, probe_free_hz=40.0)
    check(r["verdict"] == "same" and r["solver"]["k"] == 3,
          "I 给出 f_cpu=40 后求解器与实测一致（k=3）")

    d2 = os.path.join(tmp, "20260101-000001")
    os.makedirs(d2)
    with open(os.path.join(d2, "windows.jsonl"), "w") as f:
        f.write(json.dumps({"k": 3, "M1_batches": 40, "I_game_ms": 25.0}) + "\n")
    r = solver.replay(d2)
    check("error" in r and "R6" in r["error"], "I 早于 R 组的目录 -> 明确报 no R6，而不是给个数")

    # 1a：有 p95 字段时必须用 p95 做决策，并把比值报出来
    d3 = os.path.join(tmp, "20260101-000002")
    os.makedirs(d3)
    with open(os.path.join(d3, "run.json"), "w") as f:
        json.dump({"env": {"refresh_hz": 120.0}, "config": {"k_max": 4}}, f)
    with open(os.path.join(d3, "windows.jsonl"), "w") as f:
        for i in range(10):
            f.write(json.dumps({"t_ms": i * 333, "k": 4, "M1_batches": 40,
                                "R6_c_in_ms": 9.0, "R6_c_in_p95_ms": 10.2,
                                "P_total_ms": 4.0, "I_game_ms": 33.3}) + "\n")
    r = solver.replay(d3, probe_free_hz=30.0)
    check(r["c_in_src"] == "p95" and near(r["c_in_ms"], 10.2),
          "I 有 R6_c_in_p95_ms 时决策用 p95（%.2f）" % r["c_in_ms"])
    check(near(r["p95_over_p25"], 10.2 / 9.0, 1e-6), "I p95/p25 比值 = 1.13（≤1.15 的验收线）")
    check(r["solver"]["k"] == 4 and near(r["solver"]["l_r"], 10.2 * 30 / 1000.0, 1e-3),
          "I L_r 用 p95 算：10.2*30/1000 = 0.306")

    # c_out 必须用 P_work/k（不含 Present/credit 的等待）。2026-11-28 06:06 实测
    # P_total/k = 8.69 ms 而 P_work/k = 0.19 ms：差 45×，用错口径会把 L_c 报成 1.04。
    d4 = os.path.join(tmp, "20260101-000003")
    os.makedirs(d4)
    with open(os.path.join(d4, "windows.jsonl"), "w") as f:
        for i in range(10):
            f.write(json.dumps({"t_ms": i * 333, "k": 2, "M1_batches": 40,
                                "R6_c_in_ms": 7.3, "R6_c_in_p95_ms": 7.42,
                                "P_total_ms": 17.4, "P_work_ms": 0.38,
                                "I_game_ms": 20.0}) + "\n")
    r = solver.replay(d4, probe_free_hz=50.0)
    check(near(r["c_out_ms"], 0.19) and "P_work" in r["c_out_src"],
          "I c_out 用 P_work/k = 0.19 ms（不是 P_total/k 的 8.70）")
    check(near(r["c_out_total_ms"], 8.70), "I P_total/k 仍作为上界报出来（8.70 ms）")
    check(r["solver"]["l_c"] < 0.03,
          "I 因此 L_c = %.3f < 1（若用 P_total 会是 1.04，误判 120 Hz 不可达）"
          % r["solver"]["l_c"])
finally:
    shutil.rmtree(tmp, ignore_errors=True)

print("\n%d checks, %d failure(s)" % (checks, fails))
raise SystemExit(0 if fails == 0 else 1)
