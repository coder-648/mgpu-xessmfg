#!/usr/bin/env python3
"""df_wave.py 的自检：用合成 metrics 钉住「哪四个数、怎么算、什么时候判 FAIL」。

为什么用合成数据：判据是**算术定义**（样本去重、次/秒、方向反转），真机数据只能校核。
更重要的是三个容易写错的地方，本自检各钉一条：

  A. `K_probe_free_hz` 每个 1 s 窗口都会重复写同一个采样 ⇒ 去重后样本数 = 真实探针次数，
     max/min 只反映**探针之间**的变化（不是窗口数）。
  B. `K_k_switches` 是累计计数器 ⇒ 换档率必须用「首末差 / 时长」，否则越跑越像在换档。
  C. 2->3->2->3 与 2->3（一次台阶）的换档率可能相同，只有 `reversals` 能分开
     —— 这就是「追波动」与「换了一次档」的区别。

另外钉住两条数据形状：
  D. `events.jsonl` 的 `kind=decision` 才是 `f_cap` 轨迹（其它事件没有 `f_cap`）。
  E. 没有 `frames.jsonl` 时 slip 一栏必须明确说没有，而不是给 0（假的 PASS）。
"""
import importlib.util
import json
import os
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
TOOL = os.path.join(ROOT, "dynamic_frame", "scripts", "df_wave.py")

_spec = importlib.util.spec_from_file_location("df_wave", TOOL)
dw = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(dw)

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


def write_run(d, ks, probes, caps=None, frames=None, switches=None):
    """写一个 metrics 目录：windows / events / frames 都按真实字段名。"""
    os.makedirs(d, exist_ok=True)
    sw = 0
    windows = []
    for i, k in enumerate(ks):
        if i > 0 and ks[i] != ks[i - 1]:
            sw = sw + 1 if switches is None else switches[i]
        windows.append({"t_ms": i * 1000.0, "win_s": i + 1.0, "refresh_hz": 120,
                        "k": k, "k_max": 4, "m": 1, "K_k_switches": sw,
                        "K_probe_free_hz": probes[i] if i < len(probes) else probes[-1],
                        "K_pending": 2})
    with open(os.path.join(d, "windows.jsonl"), "w") as f:
        for r in windows:
            f.write(json.dumps(r) + "\n")
    with open(os.path.join(d, "events.jsonl"), "w") as f:
        for i, k in enumerate(ks):
            cap = caps[i] if caps and i < len(caps) else (probes[i] if i < len(probes) else 50.0)
            f.write(json.dumps({"t_ms": i * 1000.0, "kind": "decision", "sev": "info",
                                "src": "probe", "f_cap": cap, "k": k}) + "\n")
    if frames is not None:
        with open(os.path.join(d, "frames.jsonl"), "w") as f:
            for r in frames:
                f.write(json.dumps(r) + "\n")
    return d


def synth_frames(n, k=2, step=0.0):
    rows, ref = [], 1000
    for i in range(n):
        if i > 0:
            ref += k + (1 if step and i % 20 == 0 else 0)
        rows.append({"sync_refresh": ref, "sync_qpc_ms": 1000.0 + i * 16.667,
                     "t_ms": 1000.0 + i * 16.667 - 1.0, "k": k, "m": 1,
                     "emitted": k, "phase": 0.5})
    return rows


tmp = tempfile.mkdtemp(prefix="df_wave_")

print("== A. 平探针：max/min = 1，判 FLAT；重复写不增加样本数 ==")
d = write_run(os.path.join(tmp, "a_flat"), [2] * 40, [50.0] * 40)
r = dw.report(d)["probe"]
check(r["n"] == 1, "40 个窗口只算 1 个样本（重复写被去重）：n=%d" % r["n"])
check(near(r["ratio"], 1.0), "max/min = 1.00")
check(r["verdict"] == "INVALID", "样本 <5 判 INVALID（不拿单点当「平」）：%s" % r["verdict"])

print("== B. 波动的探针：max/min 1.4，判 WAVE；样本数 = 变化次数 ==")
probe = [60.1, 55.2, 47.8, 44.3, 52.0, 58.6, 61.0, 46.9, 43.2, 57.4]
ks = [2 if p >= 58.5 else 3 for p in probe]
probes = []
for p in probe:
    probes += [p] * 4                      # 每个采样占 4 个窗口
d = write_run(os.path.join(tmp, "b_wave"), ks * 4, probes)
r = dw.report(d)["probe"]
check(r["n"] == len(probe), "样本数 = 探针次数 %d（不是窗口数 40）：n=%d" % (len(probe), r["n"]))
check(near(r["ratio"], 61.0 / 43.2, 1e-2), "max/min = %.2f" % r["ratio"])
check(r["verdict"] == "WAVE", "判 WAVE（>=1.30）：%s" % r["verdict"])

print("== C. 换档率用累计计数器：一次台阶 vs 每秒来回 ==")
one_step = [2] * 20 + [3] * 20
d = write_run(os.path.join(tmp, "c_step"), one_step, [55.0] * 40)
k = dw.report(d)["k"]
check(k["switches"] == 1 and near(k["rate_per_s"], 1 / 39.0, 1e-6),
      "一次台阶：switches=1、rate=%.4f/s" % k["rate_per_s"])
check(k["reversals"] == 0, "一次台阶没有方向反转")
check(k["verdict"] == "PASS", "一次台阶判 PASS")

flip = [2, 3] * 20
d = write_run(os.path.join(tmp, "c_flip"), flip, [55.0] * 40)
k = dw.report(d)["k"]
check(k["switches"] == 39, "来回 40 窗 = 39 次换档（用首末差）：%d" % k["switches"])
check(k["verdict"] == "FAIL", "判 FAIL（>0.5/s）：%.2f/s" % k["rate_per_s"])
check(k["reversals"] >= 37, "方向反转 ~ 换档数（ping-pong）：%d" % k["reversals"])

print("== D. f_cap 只取 kind=decision；其它事件的 f_cap 不算 ==")
d = write_run(os.path.join(tmp, "d_events"), [2] * 10, [50.0] * 10,
              caps=[50, 52, 54, 52, 50, 48, 50, 52, 50, 48])
with open(os.path.join(d, "events.jsonl"), "a") as f:
    f.write(json.dumps({"t_ms": 100.0, "kind": "k_switch", "why": "2->3", "v": 3.0}) + "\n")
e = dw.report(d)["f_cap"]
check(e["decisions"] == 10, "decision 行 10 条（k_switch 不计）：%d" % e["decisions"])
check(e["distinct_changes"] == 9, "f_cap 变 9 次：%d" % e["distinct_changes"])
check(e["reversals"] == 3, "方向反转 = 3（++-- -++-- 的符号切换）：%d" % e["reversals"])

print("== E. 没有 frames.jsonl：slip 必须说「没有」，不能给 0 ==")
d = write_run(os.path.join(tmp, "e_nofr"), [2] * 20, [50.0] * 20)
s = dw.report(d)["slip"]
check(s["present"] is False and "frames.jsonl" in s.get("note", ""),
      "slip present=False 且说明原因：%r" % s.get("note"))

print("== F. 有 frames.jsonl：复用 df_smooth 口径，理想节奏 slip=0 ==")
d = write_run(os.path.join(tmp, "f_frames"), [2] * 20, [50.0] * 20,
              frames=synth_frames(300, k=2))
s = dw.report(d)["slip"]
check(s["present"] is True, "slip 有数据")
check("2" in s["per_k"], "按 k 分组出现 k=2")
check(near(s["per_k"]["2"]["slip_per_s"], 0.0), "slip = 0 /s（Δref 恰好 2）")
check(s["verdict"] == "PASS", "判 PASS")

print("== G. 目录里没有 metrics：给出可读原因，退出码 1 ==")
empty = tempfile.mkdtemp(prefix="df_wave_empty_")
rc = dw.main([empty])
check(rc == 1, "main 返回 1（没有数据不算通过）")

print("\n%d checks, %d failure(s)" % (checks, fails))
sys.exit(1 if fails else 0)
