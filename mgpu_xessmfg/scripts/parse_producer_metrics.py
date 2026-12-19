#!/usr/bin/env python3
# ============================================================================
#  mgpu_xessmfg / scripts / parse_producer_metrics.py
#
#  解析生产端日志里的 `metrics:` 行（46_PRODUCER_METRICS.md），输出：
#    · CSV（每行一个窗口，固定列顺序）
#    · 汇总（关键指标的 min/mean/max）
#    · `--check`：按 46 §4 的"达标线"判 PASS/FAIL（退出码 0/1）
#
#  用法：
#     python3 parse_producer_metrics.py <producer.log>
#     python3 parse_producer_metrics.py <producer.log> --csv out.csv
#     python3 parse_producer_metrics.py <producer.log> --check
#
#  说明：日志每条带 `[ms]` 前缀，行内是 `name(key=v key=v ...)` 的嵌套写法；
#  本脚本只按 `key=value` 抽取，**与嵌套/顺序无关**，键名在文件里唯一。
# ============================================================================
import argparse
import os
import re
import statistics
import sys

KEY_RE = re.compile(r"([a-z_]+)=(\d+)")

COLUMNS = [
    "ms", "frames", "pub",
    "pending", "dev", "layout", "slot", "credit", "ring", "meta",
    "bb", "mv", "dp", "h", "hmiss", "hstale_use", "hstale_drop",
    "rsp", "fuseenc", "hdown", "hfused", "hcodec", "mk_ok", "mk_skip",
    "unsup", "enc", "rsp_init", "dma", "fmt",
    "slot_sum", "slot_max", "dma_sum", "dma_max",
    "rec_avg", "sub_avg", "tot_avg", "tot_max",
    "b_mv", "b_dp", "b_h",
    "lim_calls", "lim_engage", "lim_waits", "lim_wait_sum", "lim_wait_max", "lim_lk",
]

# 46 §4 达标线（每窗口判一次；切换瞬间的偶发允许在注释里说明）
THRESHOLDS = {
    "pub_ratio_min": 0.98,      # pub / frames
    "slot_max_us": 200,         # Present 里等本环槽
    "dma_max_us": 500,
    "tot_max_us": 3000,
    "hstale_drop_max": 2,
    "fail_total_max": 0,        # unsup + enc + rsp_init + dma + fmt
}


def parse(path):
    rows = []
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            if "metrics: " not in line:
                continue
            head = re.match(r"\s*\[(\d+)\]", line)
            row = {"ms": int(head.group(1)) if head else 0}
            for k, v in KEY_RE.findall(line[line.index("metrics: "):]):
                row[k] = int(v)
            rows.append(row)
    return rows


def fmt_row(row):
    out = []
    for c in COLUMNS:
        out.append(str(row.get(c, "")))
    return ",".join(out)


def summarize(rows):
    def stat(key):
        vals = [r.get(key, 0) for r in rows]
        return min(vals), statistics.fmean(vals), max(vals)

    keys = ["pub", "slot_max", "dma_max", "tot_avg", "tot_max", "hdown", "hfused",
            "rsp", "fuseenc", "hstale_drop", "ring",
            "lim_engage", "lim_waits", "lim_wait_max", "lim_lk"]
    for k in keys:
        lo, avg, hi = stat(k)
        print(f"  {k:<14} min={lo:<10.0f} mean={avg:<10.1f} max={hi:<10.0f}")
    total_frames = sum(r.get("frames", 0) for r in rows)
    total_pub = sum(r.get("pub", 0) for r in rows)
    if total_frames:
        print(f"  pub/frames     {total_pub}/{total_frames} = {total_pub / total_frames:.4f}")


def check(rows):
    bad = 0
    for i, r in enumerate(rows, 1):
        fr = r.get("frames", 0)
        pub = r.get("pub", 0)
        credit = r.get("credit", 0)     # credit 是**预期**的限速：算作"已解释"
        fails = r.get("unsup", 0) + r.get("enc", 0) + r.get("rsp_init", 0) + \
                r.get("dma", 0) + r.get("fmt", 0)
        problems = []
        if fr and ((pub + credit) / fr) < THRESHOLDS["pub_ratio_min"]:
            problems.append(f"pub+credit/frames={(pub + credit) / fr:.3f}")
        if r.get("slot_max", 0) > THRESHOLDS["slot_max_us"]:
            problems.append(f"slot_max={r['slot_max']}")
        if r.get("dma_max", 0) > THRESHOLDS["dma_max_us"]:
            problems.append(f"dma_max={r['dma_max']}")
        if r.get("tot_max", 0) > THRESHOLDS["tot_max_us"]:
            problems.append(f"tot_max={r['tot_max']}")
        if r.get("hstale_drop", 0) > THRESHOLDS["hstale_drop_max"]:
            problems.append(f"hstale_drop={r['hstale_drop']}")
        if fails > THRESHOLDS["fail_total_max"]:
            problems.append(f"fail={fails}")
        if problems:
            bad += 1
            print(f"[FAIL] window #{i} ms={r.get('ms', 0)}: " + ", ".join(problems))
    total = len(rows)
    if total == 0:
        print("[FAIL] 没有解析到任何 metrics 行")
        return 1
    print(f"[{'PASS' if bad == 0 else 'FAIL'}] {total - bad}/{total} 个窗口达标")
    return 0 if bad == 0 else 1


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("log")
    ap.add_argument("--csv", default=None)
    ap.add_argument("--check", action="store_true")
    args = ap.parse_args()
    if not os.path.isfile(args.log):
        print(f"no such file: {args.log}", file=sys.stderr)
        return 2
    rows = parse(args.log)
    print(f"windows: {len(rows)}")
    if args.csv:
        with open(args.csv, "w", encoding="utf-8", newline="\n") as f:
            f.write(",".join(COLUMNS) + "\n")
            for r in rows:
                f.write(fmt_row(r) + "\n")
        print(f"csv: {args.csv}")
    if rows:
        summarize(rows)
    if args.check:
        return check(rows)
    return 0


if __name__ == "__main__":
    sys.exit(main())
