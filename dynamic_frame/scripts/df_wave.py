#!/usr/bin/env python3
"""波动场景（F 组）的判据汇总：把「控制器有没有在追波动」压成四个可判定的数。

为什么需要它：F1/F2（`df_42` / `df_43`）要回答的问题不是「稳不稳」，而是
「**帧率在波动时**，控制器是保持不动，还是跟着每秒跳档」。这件事同时散在
`windows.jsonl` / `events.jsonl` / `frames.jsonl` 三个文件里，而现有的
`analyze_windows.py` 只回答 hold 分布、`df_smooth.py` 只回答帧级 slip。手抄几张表
很容易把「探针散布」（场景的属性）当成「换档」（控制器的错误）。

本工具输出（每组一段）：

  probe    `K_probe_free_hz` 的**去重样本**：个数、间隔、p50/min/max、max/min。
           max/min > 1.3 = 这一场确实在波动（**输入条件**，不是通过条件）。
           去重按「连续相同值只算一次」——该字段每 1 s 窗口写一次，但只在探针刷新
           时变化，所以原始行是同一采样的重复。两次探针碰巧测到同一个值会被并成
           一次（180 s / 8 s 周期 ≈ 22 个样本，少一两个不影响判据）。
  k        `K_k_switches` 的增量 / 时长（次/秒），每档占用的时间份额，以及换档方向
           的反转次数（2->3->2->3 这种 ping-pong 的直接度量）。
  f_cap    `events.jsonl` 里 `kind=decision` 的每秒 `f_cap`：不同值个数、方向反转
           次数/秒、来源（probe / median / gpu_p95）占比。方向反转多 = 观测带宽
           不够（探针周期还要缩短），而不是死区问题。
  slip     `frames.jsonl` 的帧级 slip/s（复用 `df_smooth.py`），按 k 分组。

判定阈值（波动场景，和 `docs/RUN_PLAN_ROUND9_2026-11-28.md` 一致）：

    换档   PASS <= 0.2 /s      WARN <= 0.5 /s      FAIL > 0.5 /s（在追）
    slip   PASS <= 3.0 /s      WARN <= 6.0 /s      FAIL > 6.0 /s
    probe  只报强度：>= 1.30 = WAVE，<= 1.15 = FLAT（场景没波动，本组白跑）
    样本数 < 5 单独报 INVALID：这样的「散布」是噪声，不是分布。

用法：
    python3 dynamic_frame/scripts/df_wave.py <metrics_dir | windows.jsonl | collect_dir> [...]
        [--json]
"""
import argparse
import glob
import json
import os
import statistics
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import df_smooth  # noqa: E402  (frame-level slip lives there; do not duplicate it)

SWITCH_PASS, SWITCH_WARN = 0.2, 0.5
SLIP_PASS, SLIP_WARN = 3.0, 6.0
WAVE_RATIO, FLAT_RATIO = 1.30, 1.15


def num(row, key, default=0.0):
    v = row.get(key, default)
    if v is None:
        return float(default)
    try:
        return float(v)
    except (TypeError, ValueError):
        return float(default)


def load_jsonl(path):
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
                    continue
    except OSError:
        return None
    return rows


def resolve(path):
    """接受 metrics 目录或 windows.jsonl 本身；返回 (windows, events, frames)。"""
    d = path if os.path.isdir(path) else os.path.dirname(os.path.abspath(path))
    return (os.path.join(d, "windows.jsonl"),
            os.path.join(d, "events.jsonl"),
            os.path.join(d, "frames.jsonl"))


def tag_of(path):
    p = os.path.abspath(path)
    return os.path.basename(os.path.dirname(p)) if os.path.isfile(p) else os.path.basename(p.rstrip("/"))


def pct(vals, q):
    if not vals:
        return 0.0
    s = sorted(vals)
    i = min(len(s) - 1, max(0, int(q * (len(s) - 1) + 0.5)))
    return s[i]


def probe_block(rows, duration):
    """探针样本：连续相同值只算一次（该字段每个窗口都会重复写）。"""
    samples = []
    for r in rows:
        f = num(r, "K_probe_free_hz")
        if f <= 0.5:
            continue
        if samples and abs(samples[-1] - f) < 1e-9:
            continue
        samples.append(f)
    if not samples:
        return {"n": 0, "verdict": "INVALID", "note": "K_probe_free_hz 全 0 - probe 没跑"}
    lo, hi = min(samples), max(samples)
    ratio = (hi / lo) if lo > 0 else 0.0
    if len(samples) < 5:
        verdict = "INVALID"
    elif ratio >= WAVE_RATIO:
        verdict = "WAVE"
    elif ratio <= FLAT_RATIO:
        verdict = "FLAT"
    else:
        verdict = "MILD"
    med = statistics.median(samples)
    return {
        "n": len(samples),
        "interval_s": (duration / len(samples)) if duration > 0 else 0.0,
        "p50": med, "min": lo, "max": hi, "ratio": ratio,
        "p10": pct(samples, 0.10), "p90": pct(samples, 0.90),
        "cv_pct": (100.0 * statistics.pstdev(samples) / med)
                  if len(samples) > 1 and med > 0 else 0.0,
        "verdict": verdict,
        "samples": [round(x, 2) for x in samples],
    }


def k_block(rows, duration):
    """换档率 + 每档时间份额 + 方向反转（ping-pong 的直接度量）。"""
    ks = [int(num(r, "k")) for r in rows]
    t = [num(r, "t_ms") for r in rows]
    widths = [b - a for a, b in zip(t, t[1:]) if 0 < b - a < 5000]
    w = statistics.median(widths) if widths else 1000.0
    share = {}
    for i, k in enumerate(ks):
        dt = (t[i] - t[i - 1]) if i > 0 else w
        if not (0 < dt < 5000):
            dt = w
        share[k] = share.get(k, 0.0) + dt / 1000.0
    sw = 0
    if len(rows) > 1:
        sw = max(0, int(num(rows[-1], "K_k_switches")) - int(num(rows[0], "K_k_switches")))
    changes = [(i, ks[i - 1], ks[i]) for i in range(1, len(ks)) if ks[i] != ks[i - 1]]
    dirs = [1 if b > a else -1 for _i, a, b in changes]
    reversals = sum(1 for a, b in zip(dirs, dirs[1:]) if a != b)
    rate = (sw / duration) if duration > 0 else 0.0
    verdict = "PASS" if rate <= SWITCH_PASS else ("WARN" if rate <= SWITCH_WARN else "FAIL")
    return {
        "switches": sw, "changes": len(changes), "reversals": reversals,
        "rate_per_s": rate, "verdict": verdict,
        "share_s": {str(k): round(v, 1) for k, v in sorted(share.items())},
        "transitions": ["%d->%d" % (a, b) for _i, a, b in changes],
    }


def events_block(events, duration):
    """events.jsonl：f_cap 的每秒轨迹 + 事件计数。"""
    if events is None:
        return {"present": False, "note": "没有 events.jsonl"}
    dec = [e for e in events if e.get("kind") == "decision"]
    caps = [num(e, "f_cap") for e in dec if num(e, "f_cap") > 0.5]
    srcs = {}
    for e in dec:
        s = str(e.get("src", "?"))
        srcs[s] = srcs.get(s, 0) + 1
    changes = sum(1 for a, b in zip(caps, caps[1:]) if abs(b - a) > 0.5)
    diffs = [b - a for a, b in zip(caps, caps[1:]) if abs(b - a) > 0.5]
    reversals = sum(1 for a, b in zip(diffs, diffs[1:]) if a * b < 0)
    kinds = {}
    for e in events:
        kd = str(e.get("kind", "?"))
        kinds[kd] = kinds.get(kd, 0) + 1
    return {
        "present": True,
        "decisions": len(dec),
        "f_cap_p50": statistics.median(caps) if caps else 0.0,
        "f_cap_min": min(caps) if caps else 0.0,
        "f_cap_max": max(caps) if caps else 0.0,
        "distinct_changes": changes,
        "reversals": reversals,
        "reversals_per_s": (reversals / duration) if duration > 0 else 0.0,
        "src": srcs,
        "kinds": kinds,
    }


def slip_block(frames_path):
    """复用 df_smooth.py 的帧级口径；按 k 汇总 slip/s（波动场景放宽到 3/s）。"""
    if not os.path.exists(frames_path):
        return {"present": False, "note": "没有 frames.jsonl（--metrics-frames 没开）"}
    rows, skipped = df_smooth.load(frames_path)
    if len(rows) < 50:
        return {"present": False, "note": "frames.jsonl 只有 %d 行" % len(rows)}
    per_k = {}
    for seg in df_smooth.segments(rows, 1.0):
        if len(seg) < 2:
            continue
        for r in df_smooth.analyse_segment(seg):
            g = per_k.setdefault(r["k"], {"sec": 0.0, "valid": 0, "perfect": 0, "hitch": 0})
            g["sec"] += r["seconds"]
            g["valid"] += r["valid"]
            g["perfect"] += int(round(r["perfect_pct"] / 100.0 * r["valid"]))
            g["hitch"] += int(round(r["hitch_per_s"] * r["seconds"]))
    out = {}
    worst = 0.0
    for k, g in sorted(per_k.items()):
        if g["sec"] <= 0 or g["valid"] <= 0:
            continue
        slip = (g["valid"] - g["perfect"]) / g["sec"]
        worst = max(worst, slip)
        out[str(k)] = {
            "seconds": round(g["sec"], 1),
            "slip_per_s": slip,
            "hitch_per_s": g["hitch"] / g["sec"],
            "perfect_pct": 100.0 * g["perfect"] / g["valid"],
        }
    verdict = "PASS" if worst <= SLIP_PASS else ("WARN" if worst <= SLIP_WARN else "FAIL")
    return {"present": True, "per_k": out, "worst_slip_per_s": worst,
            "verdict": verdict, "skipped_rows": skipped}


def report(path):
    win_path, ev_path, fr_path = resolve(path)
    rows = load_jsonl(win_path)
    if not rows:
        print("%s: 读不到 %s" % (tag_of(path), win_path))
        return None
    rows.sort(key=lambda r: num(r, "t_ms"))
    duration = max(0.0, (num(rows[-1], "t_ms") - num(rows[0], "t_ms")) / 1000.0)
    res = {
        "tag": tag_of(path),
        "windows": len(rows),
        "duration_s": duration,
        "refresh_hz": num(rows[-1], "refresh_hz"),
        "probe": probe_block(rows, duration),
        "k": k_block(rows, duration),
        "f_cap": events_block(load_jsonl(ev_path), duration),
        "slip": slip_block(fr_path),
    }
    p, k, f, s = res["probe"], res["k"], res["f_cap"], res["slip"]

    print("=== %s  (%.1f s, %d windows, R=%d Hz)" %
          (res["tag"], duration, len(rows), int(res["refresh_hz"])))
    print("  probe   %-7s n=%-3d every %.1f s   p50=%.2f  min=%.2f  max=%.2f"
          "  max/min=%.2f  cv=%.1f%%" %
          (p["verdict"], p["n"], p.get("interval_s", 0.0), p.get("p50", 0.0),
           p.get("min", 0.0), p.get("max", 0.0), p.get("ratio", 0.0), p.get("cv_pct", 0.0)))
    if p.get("note"):
        print("          %s" % p["note"])
    print("  k       %-7s %.2f switches/s (%d in %.1f s, %d reversals, %s)" %
          (k["verdict"], k["rate_per_s"], k["switches"], duration, k["reversals"],
           "/".join(k["transitions"][:8]) or "-"))
    print("          share %s" % (", ".join("k=%s %.0f s" % (a, b)
                                           for a, b in k["share_s"].items()) or "-"))
    if f.get("present"):
        print("  f_cap   p50=%.2f  range %.2f..%.2f  %d jumps  %d reversals (%.2f/s)"
              "  src %s" % (f["f_cap_p50"], f["f_cap_min"], f["f_cap_max"],
                            f["distinct_changes"], f["reversals"], f["reversals_per_s"],
                            "/".join("%s %d" % (a, b) for a, b in sorted(f["src"].items()))))
        print("          events %s" % (", ".join("%s %d" % (a, b)
                                                for a, b in sorted(f["kinds"].items())) or "-"))
    else:
        print("  f_cap   %s" % f.get("note", ""))
    if s.get("present"):
        for kk, g in s["per_k"].items():
            print("  slip    k=%s  %.2f /s (perfect %.1f%%, hitch %.2f /s, %.0f s)  -> %s" %
                  (kk, g["slip_per_s"], g["perfect_pct"], g["hitch_per_s"],
                   g["seconds"], s["verdict"]))
    else:
        print("  slip    %s" % s.get("note", ""))
    print("")
    return res


def main(argv):
    ap = argparse.ArgumentParser(description="波动场景（F 组）判据汇总")
    ap.add_argument("paths", nargs="+")
    ap.add_argument("--json", action="store_true")
    a = ap.parse_args(argv)

    # 目录展开：collect 目录 -> metrics/*/windows.jsonl
    paths = []
    for p in a.paths:
        if os.path.isdir(p) and not os.path.exists(os.path.join(p, "windows.jsonl")):
            found = sorted(glob.glob(os.path.join(p, "metrics", "*", "windows.jsonl")))
            if not found:
                print("%s: 目录里既没有 windows.jsonl 也没有 metrics/*/windows.jsonl" % p)
            paths += found
        else:
            paths.append(p)
    out = [r for r in (report(p) for p in paths) if r]
    if a.json:
        print(json.dumps(out, indent=2, ensure_ascii=False))
    return 0 if out else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
