#!/usr/bin/env python3
# -*- coding: utf-8 -*-
# ============================================================================
#  tools/perf/win/analyze_pacing_replay.py
#
#  解析复现台 replay 日志（logs\pbz_replay\<prefix>*）→ 稳态 k / 输出 / 掉顶 / 探针事件，
#  用于 docs/rewrite/64 §8 的双卡动态自适应实验（E1/E2/E4/E5 的 Phase-1 指标）。
#  用法： python analyze_pacing_replay.py [log_root] [tag_prefix]
#     log_root 默认当前目录（Windows 下可在 bench\perf 里执行并传 E:\mgpu_trackb_test\logs\pbz_replay）
#  口径：rate= 每行=1s 窗；k sel 事件按相邻 rate= 行定位（±1 窗）；稳态=第 8 窗起。
# ============================================================================
import os, re, sys, glob, statistics

ROOT = sys.argv[1] if len(sys.argv) > 1 else "/mnt/e/mgpu_trackb_test/logs/pbz_replay"
PREFIX = sys.argv[2] if len(sys.argv) > 2 else "exp64_"

RATE_RE = re.compile(
    r"\[host\] rate=\d+ .*? in=([\d.]+) psup=([\d.]+) out_decl=([\d.]+) out_meas=([\d.]+)"
    r" flip=([\d.]+)Hz rpp=([\d.]+) present=([\d.]+)/([\d.]+)/([\d.]+)ms"
    r".*? band=\[(\d+),(\d+)\] k=(\d+)(.*?) ivp50=([\d.]+) ivmax=([\d.]+)"
    r".*? vper=(\d+)us.*? v4late=(\d+) pll=(\d+) corr=(-?\d+)ns")
SEL_RE = re.compile(r"\[host\] k sel: (\d+) -> (\d+) \((\w+);.*?backoff ([\d.]+)s\)")
PERF_RE = re.compile(
    r"\[perf\] 10s batch=([\d.]+)/s out=([\d.]+)/s decl=([\d.]+)/s k=(\d+) in=([\d.]+)"
    r" \| present=([\d.]+)ms prep=([\d.]+) submit=([\d.]+) idle=([\d.]+)"
    r" \| acq=(\d+) starve=(\d+) drainfail=(\d+) pairmiss=(\d+)")
XM_RE = re.compile(
    r"xm: slots=\d+ have=\d+ mvcd=\d+ pw=\d+ ph=\d+ head=\d+ acc_p50=(\d+) us"
    r" acc_p90=\d+ us tick=(\d+) us engage=(\d+) dlk=(\d+) cap=(\d+) k=(\d+)"
    r" hz=(\d+) auto=(\d+) fgt=(\d+) capt=(\d+) resets=(\d+) dlkchg=(\d+)"
    r" dmax_us=(\d+) frames=(\d+) limcalls=(\d+) engoff=(\d+) gateoff=(\d+)")
PAIR_RE = re.compile(r"\[pair2\] strict: .*? -> ([\d.]+)%")

def parse_dir(d):
    r = {"tag": os.path.basename(d)}
    p = os.path.join(d, "harness_consumer.log")
    if not os.path.isfile(p):
        return None
    sel, rates, perfs, pairs = [], [], [], []
    with open(p, encoding="utf-8", errors="replace") as f:
        for line in f:
            m = RATE_RE.search(line)
            if m:
                rates.append({
                    "win": len(rates) + 1,
                    "in": float(m.group(1)), "out_decl": float(m.group(3)),
                    "out_meas": float(m.group(4)), "flip": float(m.group(5)),
                    "rpp": float(m.group(6)), "p50": float(m.group(7)),
                    "p99": float(m.group(8)), "max": float(m.group(9)),
                    "k": int(m.group(12)), "ivp50": float(m.group(14)),
                    "ivmax": float(m.group(15)), "vper": int(m.group(16)),
                    "late": int(m.group(17)), "pll": int(m.group(18)),
                })
                continue
            m = SEL_RE.search(line)
            if m:
                sel.append({"win": len(rates), "from": int(m.group(1)),
                            "to": int(m.group(2)), "why": m.group(3)})
                continue
            m = PERF_RE.search(line)
            if m:
                perfs.append({"win": len(rates), "out": float(m.group(2)),
                              "k": int(m.group(4)), "in": float(m.group(5)),
                              "starve": int(m.group(11)), "drainfail": int(m.group(12))})
                continue
            m = PAIR_RE.search(line)
            if m:
                pairs.append(float(m.group(1)))
    pp = os.path.join(d, "xess_mfg_producer.log")
    xms = []
    if os.path.isfile(pp):
        with open(pp, encoding="utf-8", errors="replace") as f:
            for line in f:
                m = XM_RE.search(line)
                if m:
                    xms.append({"acp50": int(m.group(1)), "tick": int(m.group(2)),
                                "engage": int(m.group(3)), "resets": int(m.group(11)),
                                "dlkchg": int(m.group(12)), "dmax": int(m.group(13)),
                                "limcalls": int(m.group(15)), "engoff": int(m.group(16)), "dlk": int(m.group(4))})
    r.update(rates=rates, sel=sel, perfs=perfs, pairs=pairs, xms=xms)
    st = [x for x in rates if x["win"] >= 8] or (rates[-3:] if rates else [])
    if st:
        r["n_win"] = len(rates)
        r["k_end"] = st[-1]["k"]
        r["out_meas_med"] = statistics.median([x["out_meas"] for x in st])
        r["out_decl_med"] = statistics.median([x["out_decl"] for x in st])
        r["in_med"] = statistics.median([x["in"] for x in st])
        r["drop_frac"] = sum(1 for x in st if x["out_meas"] < 110.0) / len(st)
        r["p99_max"] = max(x["p99"] for x in st)
        r["pll_unlocked"] = sum(1 for x in st if x["pll"] == 0)
        r["sel_steady"] = [e for e in sel if e["win"] >= 8]
    return r

def main():
    dirs = sorted(d for d in glob.glob(os.path.join(ROOT, PREFIX + "*")) if os.path.isdir(d))
    rows = [x for x in (parse_dir(d) for d in dirs) if x]
    print("%-22s %3s %-4s %-6s %-6s %-5s %-5s %-6s %-4s %-4s %-4s %s" % (
        "tag", "win", "kEnd", "outM", "outD", "in", "drop", "p99mx", "pll0", "sel", "pair", "events(win@from>to)"))
    for r in rows:
        if "n_win" not in r:
            print("%-22s (no rate windows)" % r["tag"]); continue
        print("%-22s %3d %-4d %-6.1f %-6.1f %-5.1f %-5.2f %-6.1f %-4d %-4d %-4s %s" % (
            r["tag"], r["n_win"], r["k_end"], r["out_meas_med"], r["out_decl_med"],
            r["in_med"], r["drop_frac"], r["p99_max"], r["pll_unlocked"],
            len(r["sel_steady"]), ("%.0f" % r["pairs"][-1]) if r["pairs"] else "-",
            " ".join("%d@%d>%d(%s)" % (e["win"], e["from"], e["to"], e["why"]) for e in r["sel"])))
    print("\n--- per-run detail ---")
    for r in rows:
        if not r.get("rates"):
            continue
        print("\n## %s" % r["tag"])
        print("  k_path(win:k/in/outM/outD/ivp50/vper): " + " ".join(
            "%d:%d/%.1f/%.0f/%.0f/%.1f/%d" % (x["win"], x["k"], x["in"], x["out_meas"],
                                              x["out_decl"], x["ivp50"], x["vper"]) for x in r["rates"]))
        if r.get("xms"):
            z = r["xms"]
            print("  xm last3: " + " | ".join("tick=%d dlk=%d resets=%d dlkchg=%d dmax=%d limcalls=%d" % (
                x["tick"], x["dlk"], x["resets"], x["dlkchg"], x["dmax"], x["limcalls"]) for x in z[-3:]))
            print("  xm resets/dlkchg first->last: %d/%d -> %d/%d" % (
                z[0]["resets"], z[0]["dlkchg"], z[-1]["resets"], z[-1]["dlkchg"]))
        if r.get("perfs"):
            print("  perf: " + " | ".join("w%d out=%.1f k=%d in=%.1f starve=%d drainfail=%d" % (
                x["win"], x["out"], x["k"], x["in"], x["starve"], x["drainfail"]) for x in r["perfs"]))

if __name__ == "__main__":
    main()
