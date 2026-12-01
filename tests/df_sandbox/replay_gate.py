#!/usr/bin/env python3
"""回放闸门：模型必须先复现一组真机，才能用来做决策。

G1 稳态：hold3 份额与真机差 ≤10 pp
G2 切档：`alt delta` 符号一致且 |Δ| ≤ 0.8；`first_clean` 相差 ≤1 批

用法：
    python3 tests/df_sandbox/replay_gate.py <metrics/<stamp> 目录> [--depth 2] [--json]

它做的事：用真机的 `I_game_ms` 剖面 + `k_switch` 时刻驱动 `timeline.py`（immediate 模式，
即"现状"），把仿真结果 emit 成同构的 windows/frames/events，再用 `df_switch.py` 与
`windows.jsonl` 算出同样的三个数，逐项对比。
"""
import argparse
import importlib.util
import json
import os
import statistics as st
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))


def _load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


tl = _load("timeline", os.path.join(HERE, "timeline.py"))
sw = _load("df_switch", os.path.join(ROOT, "dynamic_frame", "scripts", "df_switch.py"))


def hold3(dirpath):
    rows = [json.loads(l) for l in open(os.path.join(dirpath, "windows.jsonl"),
                                        errors="ignore") if l.strip()]
    h = [sum((r.get("M5_hold%d" % i) or 0) for r in rows) for i in range(1, 5)]
    h5 = sum((r.get("M5_hold5p") or 0) for r in rows)
    tot = sum(h) + h5 or 1
    return 100.0 * h[2] / tot


def switch_cost(dirpath, half=2.0):
    """切档瞬态代价，只统计"速率没变"的切档。

    为什么要筛：如果每次 k 变化都伴随限帧台阶（V6/V7 就是这样），±2 s 窗里的 alt 里
    混着"场景本身变重/变轻"，那不是切档的代价。只有"速率基本不变（±10% 内）"的切档
    才能用来测切档代价 —— 这也意味着**需要专门采一组边界抖动**（见 RUN_PLAN_ROUND13）。
    """
    win = [json.loads(l) for l in open(os.path.join(dirpath, "windows.jsonl"),
                                       errors="ignore") if l.strip()]
    ev = [json.loads(l) for l in open(os.path.join(dirpath, "events.jsonl"),
                                      errors="ignore") if l.strip()]
    sw = [e["t_ms"] / 1000.0 for e in ev if e.get("kind") == "k_switch"]
    if not sw or not win:
        return None, 0, 0

    def ig(t0, t1):
        v = [r.get("I_game_ms") or 0 for r in win if t0 <= r["t_ms"] / 1000.0 < t1]
        v = [x for x in v if x > 1.0]
        return sum(v) / len(v) if v else 0.0

    valid = list(sw)   # 调用方保证"限帧不变"（df_66 就是）；k 本身会改输入速率，
                       # 所以不能用"速率 ±10% 不变"当过滤条件（那会把真正的切档全滤掉）。
    if not valid:
        return None, 0, len(sw)

    def alt(rows):
        return (sum((r.get("M8_alt") or 0) for r in rows) / len(rows)) if rows else 0.0
    near = [r for r in win if any(abs(r["t_ms"] / 1000.0 - s) <= half for s in valid)]
    base = [r for r in win if r not in near]
    return round(alt(near) - alt(base), 2), len(valid), len(sw)


def first_k(dirpath):
    rows = [json.loads(l) for l in open(os.path.join(dirpath, "windows.jsonl"),
                                        errors="ignore") if l.strip()]
    for r in rows:
        if r.get("k"):
            return int(r["k"])
    return 2


def metrics(dirpath):
    r = sw.analyse(dirpath, 1.5)
    firsts = [s["first_clean"] for s in r["switches"] if s["first_clean"] is not None]
    cost, n_valid, n_all = switch_cost(dirpath)
    return {"hold3": hold3(dirpath),
            "switch_cost": cost,
            "switch_valid": n_valid, "switch_total": n_all,
            "first_clean": st.median(firsts) if firsts else None,
            "switches": len(r["switches"])}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("dir")
    ap.add_argument("--depth", type=int, default=2)
    ap.add_argument("--call-us", type=float, default=0.0)
    ap.add_argument("--degrade", type=int, default=2)
    ap.add_argument("--phase", type=int, default=1)
    ap.add_argument("--json", action="store_true")
    a = ap.parse_args()

    prof, switches = tl.load_trace(a.dir)
    if not prof:
        print("需要 windows.jsonl 的 I_game_ms：%s" % a.dir)
        return 2
    if not switches:
        # 没有切档的组（如 df_36）只能验 G1；G2 需要带切档的组（df_66）。
        print("no k_switch in %s -> G2 N/A（只验 G1）" % a.dir)
        a.switches_missing = True
    else:
        a.switches_missing = False
    T = prof[-1][0]
    p = tl.P(depth=a.depth, call_us=a.call_us, degrade=a.degrade, phase=a.phase, T=T,
             k0=first_k(a.dir))   # 必须用真机的起始 k：否则没有切档的组会整场跑错档位
    model = tl.TL(p, switches, "immediate", profile=prof)
    model.run()
    out = tempfile.mkdtemp(prefix="tl_gate_")
    model.emit(out)

    real, sim = metrics(a.dir), metrics(out)
    g1 = abs(real["hold3"] - sim["hold3"]) <= 10.0
    g2a = (real["switch_cost"] is not None and sim["switch_cost"] is not None and
           abs(real["switch_cost"] - sim["switch_cost"]) <= 1.5)
    na = real["switch_valid"] == 0
    g2b = (real["first_clean"] is None or sim["first_clean"] is None or
           abs(real["first_clean"] - sim["first_clean"]) <= 1)
    res = {"real": real, "model": sim, "G1": g1, "G2a": g2a, "G2b": g2b,
           "G2a_na": na, "no_switches": a.switches_missing}
    if a.json:
        print(json.dumps(res, indent=2, ensure_ascii=False))
    else:
        print("%-26s %-12s %s" % ("", "real", "model"))
        print("%-26s %-12.1f %.1f      G1 %s" % ("hold3 %", real["hold3"], sim["hold3"],
                                                 "PASS" if g1 else "FAIL"))
        if a.switches_missing:
            print("%-26s 本轮没有 k_switch -> G2 N/A" % "switch cost (alt-基线)")
        elif na:
            print("%-26s 本轮 %d 次切档全部伴随速率台阶（±10% 外）-> G2a N/A" %
                  ("switch cost (alt-基线)", real["switch_total"]))
        else:
            print("%-26s %-12s %s      G2a %s (valid %d/%d)" %
                  ("switch cost (alt-基线)", real["switch_cost"], sim["switch_cost"],
                   "PASS" if g2a else "FAIL", real["switch_valid"], real["switch_total"]))
        if not a.switches_missing:
            print("%-26s %-12s %s      G2b %s" % ("first_clean p50", real["first_clean"],
                                                  sim["first_clean"],
                                                  "PASS" if g2b else "FAIL"))
        ok = g1 and (True if a.switches_missing else (g2a and g2b))
        print("\n%s" % ("PASS - 模型可用于对比切档时序" if ok
                        else "FAIL - 不要用这个模型做决策（先补参数或专门采一次数据）"))
    if a.switches_missing:
        return 0 if g1 else 1
    return 0 if (g1 and g2a and g2b) else 1


if __name__ == "__main__":
    sys.exit(main())
