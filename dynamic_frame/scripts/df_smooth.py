#!/usr/bin/env python3
"""输出平滑度的离线度量：以 **DXGI 的真实 vblank 计数**为准，而不是以我们的时钟为准。

为什么需要它（为什么"比人眼准"）：

  `windows.jsonl` 里的 `M2_std_vb` / `M7_cv` 是**窗口内的方差**。方差有两个致命问题：

    1. 它把两类完全不同的东西平均掉了：99% 完美 + 1% 掉帧的序列，CV 很小（看起来
       很平滑），而那 1% 恰恰是人眼唯一看得见的东西；
    2. 它按"相邻间隔之差"算，抓不到"整体相位漂移"（每帧都晚 0.3 vb 是看不见的，
       而每 10 帧晚一下是刺眼的）——这两件事的 σ 可能一样。

  真正决定观感的是**每一张图落在哪个刷新上**。`--metrics-frames` 的
  `frames.jsonl` 每批次一行，里面有：

    sync_refresh   DXGI_FRAME_STATISTICS.SyncRefreshCount —— 硬件 vblank 计数，
                   **整数**，没有 QPC 抖动、没有采样误差；相邻两行之差就是
                   "这一批占了多少个刷新"。
    phase          frac(sync_qpc_ms / refresh_ms) —— 这一批落在网格里的相位。
    emitted        XeFG 实际发出的张数（< k 说明库丢了一张生成帧）。
    k, m, out_vb   这一批应有的刷新数 = k·m。

  于是平滑度可以写成三个**可判定**的数（本工具的输出）：

    slip/s    每秒钟"这一批没有正好占 k·m 个刷新"的次数   ← 人眼看得见的那类
    hitch/s   其中"多占 ≥2 个刷新"（卡顿）的次数           ← 最刺眼
    phase_p99 相位偏差的 p99（单位：vb）                   ← 看得见的是抖动，不是偏移

  **判读阈值**（120 Hz，1 vb = 8.33 ms，一整个理想间隔 = 1.0 vb）：

    PASS   slip ≤ 0.5/s 且 hitch ≤ 0.1/s 且 phase_p99 ≤ 0.25 vb
    WARN   slip ≤ 2.0/s 且 hitch ≤ 0.5/s 且 phase_p99 ≤ 0.50 vb
    FAIL   超过上面任一条
    INVALID  stale > 5%（计数器冻结/漂移）—— 先修数据，不判画面

  为什么需要 INVALID：实测 `sync_qpc_ms` 会冻结（某 run 里 4.9 s 同值），冻结段的
  Δref=0 会被读成"两批挤一个刷新"（假超供）。stale 判据见下。

  **它看不见什么**（必须说清楚）：批次边界之间的 k−1 张生成帧是 XeFG 内部
  present 的，DXGI 的 frame statistics 只统计我们自己的 Present。所以"Δref=3"
  既可能是 1,1,1 也可能是 1,2,0 的排布 —— 那是库内 pacer 的事（D5）。要看那一层
  只能用 PresentMon 的 ETW（`msBetweenDisplayChange`），或改成自己插值。

用法：
    python3 dynamic_frame/scripts/df_smooth.py <frames.jsonl | metrics_dir> [...]
        [--json] [--min-batches 50] [--gap-s 1.0]

    metrics_dir 会取其中的 frames.jsonl；多个文件一起给就逐个报告。
    没有 `sync_refresh` 的 trace（窗口化/分层窗口下 GetFrameStatistics 可能不支持）
    会明确报 "no vblank counter"，而不是静默给 0。
"""
import argparse
import glob
import json
import os
import statistics
import sys

# 判定阈值（120 Hz 口径；8.33 ms/vb）。给 OSD/CI 用的单一口径，不随场景改。
PASS_SLIP, PASS_HITCH, PASS_PHASE = 0.5, 0.1, 0.25
WARN_SLIP, WARN_HITCH, WARN_PHASE = 2.0, 0.5, 0.50
# 显示侧计数器冻结/漂移的比例上限：超过就不判平滑度，只判"数据不可用"。
STALE_MAX_PCT = 5.0


def load(path):
    rows, skipped = [], 0
    with open(path, "r", encoding="utf-8", errors="ignore") as f:
        for ln in f:
            ln = ln.strip()
            if not ln:
                continue
            try:
                r = json.loads(ln)
            except ValueError:
                continue
            if float(r.get("sync_refresh", 0) or 0) <= 0 or float(r.get("sync_qpc_ms", 0) or 0) <= 0:
                skipped += 1
                continue
            rows.append(r)
    return rows, skipped


def segments(rows, gap_s):
    """按 sync 时间轴切段：>gap_s 的空洞视为重锚/换场景，不参与统计。"""
    out, cur = [], [rows[0]]
    for r in rows[1:]:
        if r["sync_qpc_ms"] - cur[-1]["sync_qpc_ms"] > gap_s * 1000.0:
            out.append(cur)
            cur = [r]
        else:
            cur.append(r)
    out.append(cur)
    return out


def pct(vals, q):
    if not vals:
        return 0.0
    s = sorted(vals)
    i = min(len(s) - 1, max(0, int(q * (len(s) - 1) + 0.5)))
    return s[i]


def analyse_segment(seg):
    """一个连续段按 (k,m) 分组统计；换档段会被自然拆开（不同 k 不混算相位）。"""
    # 先算"同一个 sync_refresh 连续出现了几行"——这是区分"计数器冻结"与"两批挤一个刷新"
    # 的唯一办法：冻结是一条长游程（几十行同值），超供只是成对（2 行同值）。
    runlen = {}
    i = 0
    n = len(seg)
    while i < n:
        j = i
        while j + 1 < n and seg[j + 1]["sync_refresh"] == seg[i]["sync_refresh"]:
            j += 1
        for t in range(i, j + 1):
            runlen[t] = j - i + 1
        i = j + 1

    groups = {}
    for idx, b in enumerate(seg[1:], start=1):
        a = seg[idx - 1]
        d = int(round(b["sync_refresh"] - a["sync_refresh"]))
        dt = float(b["sync_qpc_ms"]) - float(a["sync_qpc_ms"])
        lead = float(b["sync_qpc_ms"]) - float(b.get("t_ms", 0.0) or 0.0)
        k = int(b.get("k", 0) or 0)
        m = int(b.get("m", 1) or 1)
        ideal = k * m
        if ideal <= 0:
            continue
        g = groups.setdefault((k, m), {"n": 0, "perfect": 0, "early": 0, "same": 0,
                                       "late": 0, "stall": 0, "emit_short": 0, "stale": 0,
                                       "phase": [], "lead": [],
                                       "t0": b["t_ms"], "t1": b["t_ms"]})
        g["n"] += 1
        g["t1"] = b["t_ms"]   # 用我们自己的单调时钟算时长：sync 冻结时它会“停走”
        # 显示侧计数器是**异步采样**：XeFG 在内部 present，我们的 Present 返回时统计可能
        # 还没前进。所以"冻结"的判据只能是计数在同一条游程上停了 ≥3 行（几十行同值）；
        # 只有 2 行同值那是"两批挤进同一个刷新"，属于要报的 same，不是坏数据。
        # `lead`（sync − t）能散到 −26 ms，不是无效，只作诊断。
        stale = runlen.get(idx, 1) >= 3
        if stale:
            g["stale"] += 1
            continue
        if d == ideal:
            g["perfect"] += 1
            g["phase"].append(float(b.get("phase", 0.0) or 0.0))
        elif d == 0:
            g["same"] += 1
        elif d < ideal:
            g["early"] += 1
        elif d == ideal + 1:
            g["late"] += 1
        else:
            g["stall"] += 1
        if int(b.get("emitted", k) or k) < k:
            g["emit_short"] += 1
        if -1000.0 < lead < 1000.0:
            g["lead"].append(lead)
    out = []
    for (k, m), g in sorted(groups.items()):
        dur = (g["t1"] - g["t0"]) / 1000.0
        valid = g["n"] - g["stale"]
        if dur <= 0.0 or valid <= 0:
            continue
        ph = g["phase"]
        med = statistics.median(ph) if ph else 0.0
        dev = [abs(x - med) for x in ph]
        out.append({
            "k": k, "m": m, "batches": g["n"], "valid": valid, "seconds": dur,
            "stale_pct": 100.0 * g["stale"] / g["n"],
            "batch_per_s": g["n"] / dur,
            "perfect_pct": 100.0 * g["perfect"] / valid,
            "slip_per_s": (valid - g["perfect"]) / dur,
            "hitch_per_s": g["stall"] / dur,
            "early_per_s": g["early"] / dur,
            "same_vblank_per_s": g["same"] / dur,
            "late_per_s": g["late"] / dur,
            "emit_short_pct": 100.0 * g["emit_short"] / valid,
            "phase_std_vb": statistics.pstdev(ph) if len(ph) > 1 else 0.0,
            "phase_p99_vb": pct(dev, 0.99),
            "lead_p50_ms": pct(g["lead"], 0.50),
            "lead_p99_ms": pct(g["lead"], 0.99),
        })
    return out


def verdict(r):
    # 先判数据有效性：显示侧计数器冻结/漂移的窗口不能拿来判平滑度。
    if r["stale_pct"] > STALE_MAX_PCT:
        return "INVALID"
    if (r["slip_per_s"] <= PASS_SLIP and r["hitch_per_s"] <= PASS_HITCH
            and r["phase_p99_vb"] <= PASS_PHASE):
        return "PASS"
    if (r["slip_per_s"] <= WARN_SLIP and r["hitch_per_s"] <= WARN_HITCH
            and r["phase_p99_vb"] <= WARN_PHASE):
        return "WARN"
    return "FAIL"


def tag_of(path):
    """collect_<ts>/metrics/<ts>/frames.jsonl -> 'collect_<ts>/<ts>'（截断显示）。"""
    parts = path.replace("\\", "/").split("/")
    try:
        i = parts.index("logs")
        col = parts[i + 1] if len(parts) > i + 1 else ""
        met = parts[-2]
        col = col.replace("collect_", "")[:15]
        return (col + "/" + met)[:24]
    except ValueError:
        return os.path.basename(os.path.dirname(path))[:24] or "frames.jsonl"


def signature(rows):
    """同一份 trace 常被复制进多个 collect_*/，按内容签名去重。"""
    if len(rows) < 2:
        return None
    return (len(rows), rows[0]["sync_refresh"], rows[-1]["sync_refresh"])


def report(path, rows, skipped, min_batches, gap_s):
    tag = tag_of(path)
    if not rows:
        print("%-26s no vblank counter (GetFrameStatistics unsupported here?) - %d rows skipped"
              % (tag, skipped))
        return []
    res = []
    for seg in segments(rows, gap_s):
        if len(seg) < min_batches:
            continue
        for r in analyse_segment(seg):
            if r["batches"] < max(2, min_batches // 2):
                continue
            r["file"] = path
            res.append(r)
            print("%-26s k=%d m=%d %6d batch(%4d valid) %6.1fs %5.1f/s  perfect %5.1f%%  "
                  "slip %5.2f/s  hitch %5.2f/s (early %5.2f same %4.2f late %5.2f)  "
                  "phase p99 %6.3f vb  lead p50 %6.2f p99 %6.2f ms  emit<k %4.1f%%  "
                  "stale %4.1f%%  %s"
                  % (tag, r["k"], r["m"], r["batches"], r["valid"], r["seconds"],
                     r["batch_per_s"], r["perfect_pct"], r["slip_per_s"], r["hitch_per_s"],
                     r["early_per_s"], r["same_vblank_per_s"], r["late_per_s"],
                     r["phase_p99_vb"], r["lead_p50_ms"], r["lead_p99_ms"],
                     r["emit_short_pct"], r["stale_pct"], verdict(r)))
    return res


def main(argv):
    ap = argparse.ArgumentParser(add_help=True)
    ap.add_argument("paths", nargs="+")
    ap.add_argument("--json", action="store_true", help="machine-readable output")
    ap.add_argument("--min-batches", type=int, default=50)
    ap.add_argument("--gap-s", type=float, default=1.0)
    a = ap.parse_args(argv)

    files = []
    for p in a.paths:
        if os.path.isdir(p):
            files += sorted(glob.glob(os.path.join(p, "**", "frames.jsonl"), recursive=True))
        elif any(c in p for c in "*?["):
            files += sorted(glob.glob(p, recursive=True))
        else:
            files.append(p)
    if not files:
        print("no frames.jsonl found", file=sys.stderr)
        return 2

    out = []
    seen = set()
    for f in files:
        rows, skipped = load(f)
        sig = signature(rows)
        if sig is not None and sig in seen:
            print("%-26s (same trace as an earlier file - skipped)" % tag_of(f))
            continue
        seen.add(sig)
        out += report(f, rows, skipped, a.min_batches, a.gap_s)
    if a.json:
        print(json.dumps(out, indent=2))
    if not out:
        return 2
    if any(verdict(r) == "FAIL" for r in out):
        return 1
    if any(verdict(r) == "INVALID" for r in out):
        return 3          # 数据不可用（计数器冻结），不是画面不好
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
