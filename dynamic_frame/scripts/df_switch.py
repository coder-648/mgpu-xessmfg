#!/usr/bin/env python3
"""切档代价分析：把每次 `k_switch` 前后的 alt / hold / 逐批 out_vb 对齐打印出来。

为什么要它：切档的代价是**逐批**的（我们测到"±2 s 的 hold 被打散到 1/2/3/4 桶"），
而 windows.jsonl 是 1 s 窗、frames.jsonl 是每批一行、`k_switch` 又在 events.jsonl。
三个文件不按事件对齐，就只能靠"感觉变好了"。

这个工具给两件事：

  1. **每次切档的记录**（`--json` 可直接进 switch journal）：
       t、from→to、切换时的 pending、±W 秒的 alt 均值与 hold 分布、
       之后前 4 批的 out_vb / phase / emitted、以及"几批之后才连续 3 批正确"
  2. **汇总**：切档次数、alt 增量的中位、settle 批数的中位、慢调用（>500 µs）次数

`K_interp_call_us`（v0.1.13 起）也会被汇总 —— 那是 `SetNumInterpolatedFrames` 本身的耗时，
过去完全没测过。

用法：
    python3 dynamic_frame/scripts/df_switch.py <collect 目录 | metrics 目录> [--since PREFIX]
        [--window 1.5] [--json]
"""
import argparse
import collections
import glob
import json
import os
import statistics as st
import sys


def load(path):
    rows = []
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            for line in f:
                line = line.strip()
                if not line:
                    continue
                try:
                    rows.append(json.loads(line))
                except ValueError:
                    pass
    except OSError:
        return None
    return rows


def num(r, k):
    v = r.get(k, 0) or 0
    try:
        return float(v)
    except (TypeError, ValueError):
        return 0.0


def resolve(paths, since=""):
    out = []
    for p in paths:
        if os.path.isdir(p):
            if os.path.exists(os.path.join(p, "windows.jsonl")):
                out.append(p)
                continue
            found = sorted(glob.glob(os.path.join(p, "metrics", "*")))
            if not found:
                found = sorted(glob.glob(os.path.join(p, "*")))
                found = [d for d in found
                         if os.path.exists(os.path.join(d, "windows.jsonl"))]
            if since:
                found = [d for d in found if os.path.basename(d).startswith(since)]
            out += found
        else:
            out.append(os.path.dirname(os.path.abspath(p)))
    # 去重、保序
    seen, uniq = set(), []
    for d in out:
        if d not in seen:
            seen.add(d)
            uniq.append(d)
    return uniq


def holds(rows):
    c = [sum(num(r, "M5_hold%d" % i) for r in rows) for i in range(1, 5)]
    c.append(sum(num(r, "M5_hold5p") for r in rows))
    tot = sum(c) or 1
    return ["%.0f%%" % (100.0 * v / tot) for v in c]


def alt_mean(rows):
    return (sum(num(r, "M8_alt") for r in rows) / len(rows)) if rows else 0.0


def first_clean(batches, k, run=3):
    """第一批"此后连续 run 批 out_vb == k"的序号（1 基）。没有就 None。"""
    ok = [1 if int(round(num(b, "out_vb"))) == k else 0 for b in batches]
    for i in range(len(ok)):
        if sum(ok[i:i + run]) == run:
            return i + 1
    return None


def analyse(dirpath, window):
    win = load(os.path.join(dirpath, "windows.jsonl")) or []
    ev = load(os.path.join(dirpath, "events.jsonl")) or []
    fr = load(os.path.join(dirpath, "frames.jsonl"))
    win.sort(key=lambda r: num(r, "t_ms"))
    sw = [e for e in ev if e.get("kind") == "k_switch"]
    dec = [e for e in ev if e.get("kind") == "decision"]
    # 旧版本（<=0.1.12）的 frames.jsonl 用的是 QPC 自开机时间，与 windows/events 不同源：
    # 那种数据不能按事件对齐，直接跳过逐批部分并明确告警（v0.1.13 起已修）。
    frame_epoch_ok = True
    if fr:
        f0 = min((num(b, "t_ms") for b in fr), default=0.0)
        w1 = max((num(r, "t_ms") for r in win), default=0.0)
        if w1 > 0 and f0 > 2.0 * max(w1, 1.0):
            frame_epoch_ok = False
            fr = None
    recs = []
    for e in sw:
        t = num(e, "t_ms") / 1000.0
        why = str(e.get("why", "?"))
        parts = why.split("->")
        from_k = int(parts[0]) if parts and parts[0].isdigit() else 0
        to_k = int(parts[-1]) if parts and parts[-1].isdigit() else int(num(e, "v"))
        before = [r for r in win if t - window <= num(r, "t_ms") / 1000.0 < t]
        after = [r for r in win if t < num(r, "t_ms") / 1000.0 <= t + window]
        pend = None
        for d in dec:
            if num(d, "t_ms") / 1000.0 <= t:
                pend = num(d, "pending")
        batches = []
        if fr:
            batches = [b for b in fr if num(b, "t_ms") >= t * 1000.0 - 0.5][:6]
        recs.append({
            "t_s": round(t, 1), "from_k": from_k, "to_k": to_k,
            "pending": pend,
            "alt_before": round(alt_mean(before), 2), "alt_after": round(alt_mean(after), 2),
            "hold_before": holds(before), "hold_after": holds(after),
            "batches": [{"dt_ms": round(num(b, "t_ms") / 1000.0 - t, 1),
                         "out_vb": int(round(num(b, "out_vb"))),
                         "k": int(num(b, "k")), "phase": round(num(b, "phase"), 3),
                         "emitted": int(num(b, "emitted"))} for b in batches],
            "first_clean": first_clean(batches, to_k) if batches else None,
        })
    call_us = [num(r, "K_interp_call_us") for r in win if num(r, "K_interp_call_us") > 0]
    return {
        "tag": os.path.basename(dirpath.rstrip("/")),
        "windows": len(win), "frames": len(fr) if fr is not None else 0,
        "switches": recs,
        "call_us_p50": (st.median(call_us) if call_us else 0),
        "call_us_max": (max(call_us) if call_us else 0),
        "call_us_n": len(call_us),
        "frame_epoch_ok": frame_epoch_ok,
    }


def fmt(run):
    lines = ["=== %s  (%d windows, %d frames, %d switches, SetNumInterpolatedFrames p50 %.0f us / max %.0f us)"
             % (run["tag"], run["windows"], run["frames"], len(run["switches"]),
                run["call_us_p50"], run["call_us_max"])]
    if not run["switches"]:
        lines.append("  (no k_switch)")
        return "\n".join(lines)
    if not run.get("frame_epoch_ok", True):
        lines.append("  ! frames.jsonl 与 events 不同源（<=0.1.12），逐批部分跳过")
    for s in run["switches"]:
        tail = ""
        if s["batches"]:
            seq = " ".join("%d" % b["out_vb"] for b in s["batches"])
            tail = "  out_vb: %s  first_clean=%s" % (seq, s["first_clean"])
        lines.append("  t=%6.1fs %d->%d pending=%s alt %.1f->%.1f | hold %s -> %s%s" % (
            s["t_s"], s["from_k"], s["to_k"],
            ("%.0f" % s["pending"]) if s["pending"] is not None else "-",
            s["alt_before"], s["alt_after"],
            "/".join(s["hold_before"]), "/".join(s["hold_after"]), tail))
    return "\n".join(lines)


def summarise(runs):
    deltas, settles, slow = [], [], 0
    for run in runs:
        if run["call_us_max"] > 500:
            slow += 1
        for s in run["switches"]:
            deltas.append(s["alt_after"] - s["alt_before"])
            if s["first_clean"] is not None:
                settles.append(s["first_clean"])
    med = lambda v: st.median(v) if v else 0
    return {
        "runs": len(runs),
        "switches": sum(len(r["switches"]) for r in runs),
        "alt_delta_p50": round(med(deltas), 2),
        "settle_batches_p50": med(settles),
        "runs_with_slow_call": slow,
    }




def pair_cost(dir_a, dir_b, half=2.0):
    """成对差分：同一动态场景跑两遍（A 正常 / B 强制切档），把切档代价从场景里剥出来。

    为什么按 (k, I_game 分桶) 对齐而不是按时间：真实场景里两次走位不可能逐秒相同，
    但"同样的 k + 同样的输入速率"下 A 的 alt 可以直接当作 B 的期望值。
        代价样本 = alt_B(t) − mean(alt_A | 同 k、同 I_game 桶)
    只统计 B 里切档 ±half 秒的窗口 —— 其余窗口的差就是走位差异，不该算进切档。
    """
    def load(d):
        w = [json.loads(l) for l in open(os.path.join(d, "windows.jsonl"),
                                         errors="ignore") if l.strip()]
        e = [json.loads(l) for l in open(os.path.join(d, "events.jsonl"),
                                         errors="ignore") if l.strip()]
        return w, e

    wa, _ = load(dir_a)
    wb, eb = load(dir_b)
    sw = [x["t_ms"] / 1000.0 for x in eb if x.get("kind") == "k_switch"]
    if not wa or not wb or not sw:
        return None

    def bucket(r):
        return (int(r.get("k") or 0), int(round((r.get("I_game_ms") or 0) / 2.0)))

    ref = {}
    for r in wa:
        ref.setdefault(bucket(r), []).append(r.get("M8_alt") or 0)
    base_by_k = {}
    for r in wa:
        base_by_k.setdefault(int(r.get("k") or 0), []).append(r.get("M8_alt") or 0)

    samples = []
    for r in wb:
        t = r["t_ms"] / 1000.0
        if not any(abs(t - s) <= half for s in sw):
            continue
        v = ref.get(bucket(r)) or base_by_k.get(int(r.get("k") or 0)) or [0]
        samples.append((r.get("M8_alt") or 0) - sum(v) / len(v))
    if not samples:
        return None
    return {"switches": len(sw), "windows": len(samples),
            "cost_p50": round(st.median(samples), 2),
            "cost_p90": round(sorted(samples)[int(0.9 * (len(samples) - 1))], 2)}


def main_pair(a_dir, b_dir, as_json):
    res = pair_cost(a_dir, b_dir)
    if res is None:
        print("成对差分需要：A/B 都有 windows.jsonl，且 B 里有 k_switch")
        return 1
    if as_json:
        print(json.dumps(res, ensure_ascii=False))
    else:
        print("=== pair: %s (normal) vs %s (k-cycle)" %
              (os.path.basename(a_dir.rstrip("/")), os.path.basename(b_dir.rstrip("/"))))
        print("  forced switches %d, windows near them %d" % (res["switches"], res["windows"]))
        print("  switch cost (alt − 同 k/同速率 的基线)  p50 %+.2f  p90 %+.2f" %
              (res["cost_p50"], res["cost_p90"]))
    return 0


def main(argv):
    ap = argparse.ArgumentParser(description="切档代价（alt / hold / 逐批 out_vb / 调用耗时）")
    ap.add_argument("paths", nargs="*")
    ap.add_argument("--pair", nargs=2, metavar=("A", "B"), default=None,
                    help="成对差分：A=正常跑、B=强制切档跑（同一动态场景）")
    ap.add_argument("--since", default="")
    ap.add_argument("--window", type=float, default=1.5)
    ap.add_argument("--json", action="store_true")
    a = ap.parse_args(argv)
    if a.pair:
        return main_pair(a.pair[0], a.pair[1], a.json)
    if not a.paths:
        ap.error("需要 metrics 目录，或 --pair A B")
    runs = [analyse(d, a.window) for d in resolve(a.paths, a.since)]
    runs = [r for r in runs if r is not None]
    if a.json:
        print(json.dumps({"runs": runs, "summary": summarise(runs)}, indent=2, ensure_ascii=False))
        return 0
    for r in runs:
        print(fmt(r))
    s = summarise(runs)
    print("\nsummary: %d run(s), %d switch(es), alt delta p50 %+.2f, settle %s batch(es) p50, "
          "runs with SetNumInterpolatedFrames >500us: %d" %
          (s["runs"], s["switches"], s["alt_delta_p50"], s["settle_batches_p50"],
           s["runs_with_slow_call"]))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

