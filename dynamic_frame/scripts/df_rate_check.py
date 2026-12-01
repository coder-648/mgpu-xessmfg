#!/usr/bin/env python3
"""估计器的"是否修好"判定器：把 windows.jsonl 里三件事一次算完并给 PASS/FAIL。

为什么需要它：上一轮（`collect_20261129_052645`）pframe 高估 2× 是**逐窗口**的现象
（`src=4` 且 `f_frame > 1.25×probe`），人工看 p50 看不出来；而 `df_wave.py` 只看换档/slip。
这个工具专门判"修复是否生效"，规则写死在这里，避免每次现场现编阈值。

三条规则（对应 ROUND11 的失败与修复）：

  R1  默认配置下 `K_f_cap_src` 不应出现 4（pframe 已默认关）。
  R2  若出现 src=4（实验组），那个窗口的 `K_f_free_frame_hz` 必须落在 probe 的 0.8..1.25 倍内
      （失败样本统计：84–100% 的 src=4 窗口是 ~2×）。
  R3  换档频率 ≤ 0.2 次/秒（固定限帧场景）；> 0.5 次/秒 = 在追噪声。
  另外报：探针"格子"（相邻差的中位）——端点差分应 <1 Hz，旧口径约 2.86 Hz。

用法：
    python3 dynamic_frame/scripts/df_rate_check.py <collect 目录 | metrics 目录 ...> [--json]
    python3 dynamic_frame/scripts/df_rate_check.py --expect-pframe   # df_61 这类实验组
"""
import argparse
import collections
import glob
import json
import os
import statistics as st
import sys

SW_PASS, SW_FAIL = 0.2, 0.5          # 换档/秒
PF_HI, PF_LO = 1.25, 0.80            # f_frame / probe 的允许区间
GRID_OLD, GRID_NEW = 2.0, 1.0        # 探针相邻差的中位：>2 = 旧口径，<1 = 端点差分


def load(path):
    rows = []
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            try:
                rows.append(json.loads(line))
            except ValueError:
                pass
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
                out.append(os.path.join(p, "windows.jsonl"))   # 直接给了一个 stamp 目录
                continue
            found = sorted(glob.glob(os.path.join(p, "metrics", "*", "windows.jsonl")))
            if not found:                       # 直接是 metrics 目录：<dir>/<stamp>/windows.jsonl
                found = sorted(glob.glob(os.path.join(p, "*", "windows.jsonl")))
            if since:                           # collect 目录会带上全部历史：按 stamp 前缀过滤
                found = [f for f in found
                         if os.path.basename(os.path.dirname(f)).startswith(since)]
            if not found:
                print("%s: 没有 windows.jsonl（也没有 */*/windows.jsonl）" % p)
            out += found
        else:
            out.append(p)
    return out


def analyse(path):
    rows = load(path)
    if not rows:
        return None
    rows.sort(key=lambda r: num(r, "t_ms"))
    dur = max(0.0, (num(rows[-1], "t_ms") - num(rows[0], "t_ms")) / 1000.0)

    src = collections.Counter(int(num(r, "K_f_cap_src")) for r in rows)
    ff = [num(r, "K_f_free_frame_hz") for r in rows]
    pf = [num(r, "K_probe_free_hz") for r in rows]

    used = [(f, p) for f, p, s in zip(ff, pf, (int(num(r, "K_f_cap_src")) for r in rows)) if s == 4]
    ratios = [f / p for f, p in used if p > 0.5 and f > 0.5]
    violations = [x for x in ratios if x > PF_HI or x < PF_LO]

    samples = []
    for v in pf:
        if v > 0.5 and (not samples or abs(samples[-1] - v) > 1e-9):
            samples.append(v)
    # 只看"相邻差 < 5 Hz"的那些：台阶组会真的改变速率，那不是量化格子。
    diffs = [abs(b - a) for a, b in zip(samples, samples[1:]) if abs(b - a) < 5.0]

    holds = [sum(num(r, "M5_hold%d" % i) for r in rows) for i in range(1, 5)]
    h5 = sum(num(r, "M5_hold5p") for r in rows)
    tot = sum(holds) + h5 or 1
    sw = int(num(rows[-1], "K_k_switches") - num(rows[0], "K_k_switches"))
    return {
        "tag": os.path.basename(os.path.dirname(path)),
        "windows": len(rows), "duration_s": round(dur, 1),
        "src": dict(sorted(src.items())),
        "pframe_windows": len(used),
        "pframe_ratio_p50": round(st.median(ratios), 3) if ratios else 0.0,
        "pframe_ratio_max": round(max(ratios), 3) if ratios else 0.0,
        "pframe_violations": len(violations),
        "probe_n": len(samples),
        "probe_step_hz": round(st.median(diffs), 2) if diffs else 0.0,
        "switches": sw, "switch_per_s": round(sw / dur, 3) if dur > 0 else 0.0,
        "hold3_pct": round(100.0 * holds[2] / tot, 1),
        "alt_per_s": round(sum(num(r, "M8_alt") for r in rows) / dur, 2) if dur > 0 else 0.0,
        "pending_p50": st.median([num(r, "K_pending") for r in rows]),
        "lat_p50_ms": round(st.median([num(r, "T3_pub_to_present_p50_us") for r in rows]) / 1000.0, 1),
    }



def verdict(r, expect_pframe):
    why, ok = [], True
    if expect_pframe:
        if r["pframe_windows"] == 0:
            ok = False
            why.append("期望 pframe 被采用，但 src=4 一次都没有")
        elif r["pframe_violations"] > 3:
            ok = False
            why.append("%d 个 src=4 窗口超出 0.8..1.25×probe（应 ≤3，之后整会话关闭）"
                       % r["pframe_violations"])
    else:
        if r["pframe_windows"] > 0:
            ok = False
            why.append("默认配置仍在用 pframe（src=4 有 %d 个窗口）" % r["pframe_windows"])
        if r["pframe_violations"] > 0:
            ok = False
            why.append("%d 个窗口的 f_frame 偏离 probe 超过 1.25×" % r["pframe_violations"])
    if r["switch_per_s"] > SW_FAIL:
        ok = False
        why.append("换档 %.2f/s > %.1f（在追噪声）" % (r["switch_per_s"], SW_FAIL))
    elif r["switch_per_s"] > SW_PASS:
        why.append("换档 %.2f/s 偏多（> %.1f）" % (r["switch_per_s"], SW_PASS))
    if r["probe_step_hz"] >= GRID_OLD:
        why.append("探针相邻差 %.2f Hz = 旧口径的格子（端点差分没生效）" % r["probe_step_hz"])
    return ok, why


def fmt(r, ok, why):
    return ("%-18s %s | src=%-18s pframe=%-3d ratio p50 %.2f max %.2f viol %d | "
            "probe %2d step %4.2fHz | sw %2d (%.2f/s) | hold3 %5.1f%% alt %.2f pend %.0f lat %.0fms%s" %
            (r["tag"][:18], "PASS" if ok else "FAIL", str(r["src"]), r["pframe_windows"],
             r["pframe_ratio_p50"], r["pframe_ratio_max"], r["pframe_violations"],
             r["probe_n"], r["probe_step_hz"], r["switches"], r["switch_per_s"],
             r["hold3_pct"], r["alt_per_s"], r["pending_p50"], r["lat_p50_ms"],
             ("  <- " + "; ".join(why)) if why else ""))


def main(argv):
    ap = argparse.ArgumentParser(description="估计器修复判定（pframe / 探针格子 / 换档）")
    ap.add_argument("paths", nargs="+")
    ap.add_argument("--expect-pframe", action="store_true",
                    help="实验组（df_61）：期望 src=4 出现，但越界样本 ≤3")
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--since", default="",
                    help="只分析 stamp 以该前缀开头的 metrics（collect 目录含全部历史）")
    a = ap.parse_args(argv)

    out, bad = [], 0
    for p in resolve(a.paths, a.since):
        r = analyse(p)
        if r is None:
            print("%s: 读不到 windows.jsonl" % p)
            continue
        ok, why = verdict(r, a.expect_pframe)
        r["pass"] = ok
        r["why"] = why
        out.append(r)
        if a.json:
            continue
        print(fmt(r, ok, why))
        bad += 0 if ok else 1
    if a.json:
        print(json.dumps(out, indent=2, ensure_ascii=False))
    else:
        print("\n%d run(s), %d FAIL" % (len(out), bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
