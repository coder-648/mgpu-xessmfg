#!/usr/bin/env python3
# ============================================================================
#  mgpu_xessmfg / tools / perf / summarize_matrix.py
#
#  把 55_PERF_MATRIX_PLAN.md §3 的矩阵跑出来的每个 run 目录，汇总成 §5 的表。
#
#  输入目录约定（run_matrix.sh 就是这么摆的）：
#     runs/
#       01_legacy_100/
#         run_meta.txt          # proto=... pct=... env=...（可选，缺失则从目录名解析）
#         perf_producer.csv     # 生产者 10s 窗口（xm_present_publish_win.cpp）
#         perf_consumer.csv     # 消费者 10s 窗口（host_window_win.cpp）
#         xess_mfg_producer.log # metrics: 行（1 Hz 流水账）+ PLAN= / [tx] / [rx]
#         harness_consumer.log  # [host] plan: / [rx] streams: / [fr-job]（stdout 捕获）
#         perf_stage.csv        # Phase 2 埋点（可选；没有就输出 `-`）
#
#  口径（与 55 §3 固定条件一致）：
#     · 丢弃 t_s <= --skip-s（默认 10 s）的窗口；
#     · 只保留 out_per_s > 0 的窗口（过滤菜单/加载帧）；
#     · 取最后 --last 个窗口（默认 3）的中位数；
#     · 带宽 = (b_mv + b_dp + b_h) × pub/s，其中 b_* 取 metrics 行的中位数。
#       注意这是**布局字节**（槽大小）；实测三条协议线上都是整块拷贝
#       （fr 固定 258 words/tile、legacy 264、raw 4B/px）⇒ 压缩没减少跨卡字节（55 §8.3）。
#
#  用法：
#     python3 tools/perf/summarize_matrix.py runs/
#     python3 tools/perf/summarize_matrix.py runs/ --csv matrix.csv --md matrix.md
# ============================================================================
import argparse
import csv
import os
import re
import statistics
import sys

PROD_COLS = ["t_s", "pub_per_s", "frames_per_s", "work_p50_us", "work_p95_us",
             "wait_p50_us", "acc_p50_us", "skip_total", "samples"]
CONS_COLS = ["t_s", "batch_per_s", "out_per_s", "k", "in_hz", "present_ms",
             "prep_ms", "submit_ms", "idle_ms", "acq", "starve", "drainfail",
             "pairmiss"]

KV_RE = re.compile(r"([a-z_]+)=(\d+)")
# plan_format(): mv(p1 i0 w0 h0 pc100 sl16 f0 L1) ...
PLAN_RE = re.compile(
    r"(\w+)\(p(\d+) i(\d+) w(\d+) h(\d+) pc(\d+) sl(\d+) f(\d+) L(\d+)\)")
# [rx] streams: mv(p1 i0 1280x720 sl16 L1) ...（没有 pc/f）
RX_RE = re.compile(r"(\w+)\(p(\d+) i(\d+) (\d+)x(\d+) sl(\d+) L(\d+)\)")


# ---------------------------------------------------------------- 基础解析
def read_windows(path, cols):
    """读 10s 窗口 CSV；列名按表头，缺列补 0；坏行跳过。缺文件返回 None。"""
    if not os.path.isfile(path):
        return None
    rows = []
    with open(path, "r", encoding="utf-8", errors="replace", newline="") as f:
        rd = csv.DictReader(f)
        for raw in rd:
            try:
                row = {}
                for c in cols:
                    v = raw.get(c, "")
                    row[c] = float(v) if v not in (None, "") else 0.0
                rows.append(row)
            except (TypeError, ValueError):
                continue
    return rows


def steady(rows, key, skip_s, last, pred=None):
    """丢前 skip_s 秒 + 只留 key>0 的窗 + 取最后 last 个；pred 可再加条件。"""
    if not rows:
        return []
    keep = [r for r in rows
            if r.get("t_s", 0.0) > skip_s and r.get(key, 0.0) > 0.0
            and (pred is None or pred(r))]
    return keep[-last:] if last > 0 else keep


def med(rows, key):
    vals = [r.get(key, 0.0) for r in rows if r.get(key) is not None]
    return statistics.median(vals) if vals else None


def acq_rate(rows):
    """perf_consumer.csv 的 acq 是**每个 10s 窗口的计数**（不是累计值）。

    源码：host_window_win.cpp 写的是 `dacq = h.n_acq - s_acq0`（窗口增量）。
    所以速率 = acq / 窗口长度；窗口长度用相邻 t_s 差（首窗按 10s）。
    """
    rates = {}
    prev_t = 0.0
    for r in rows:
        dt = (r["t_s"] - prev_t) if prev_t > 0 else 10.0
        rates[r["t_s"]] = (r["acq"] / dt) if dt > 0 else 0.0
        prev_t = r["t_s"]
    return rates


def med_rate(rows, all_rows):
    rates = acq_rate(all_rows)
    vals = [rates[r["t_s"]] for r in rows if r["t_s"] in rates]
    return statistics.median(vals) if vals else None


def med_rate(rows, all_rows):
    rates = acq_rate(all_rows)
    vals = [rates[r["t_s"]] for r in rows if r["t_s"] in rates]
    return statistics.median(vals) if vals else None


# ---------------------------------------------------------------- 生产者日志
def read_metrics(path, skip_s):
    """解析 `metrics:` 行；返回 (稳态行列表, 失败计数合计)。"""
    if not os.path.isfile(path):
        return [], {}
    rows = []
    keys = ("b_mv", "b_dp", "b_h", "unsup", "enc", "rsp_init", "dma", "fmt",
            "slot_max", "dma_max", "tot_max", "tot_avg", "rec_avg", "sub_avg",
            "slot_sum", "dma_sum", "pub", "frames", "nocon")
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            if "metrics: " not in line:
                continue
            head = re.match(r"\s*\[(\d+)\]", line)
            ms = int(head.group(1)) if head else 0
            row = {"ms": ms}
            for k, v in KV_RE.findall(line[line.index("metrics: "):]):
                if k in keys:
                    row[k] = int(v)
            rows.append(row)
    # 前缀 ms 是进程 uptime；前 skip_s 秒视为换档/建槽
    steady_rows = [r for r in rows if r["ms"] > skip_s * 1000.0]
    fails = {}
    for k in ("unsup", "enc", "rsp_init", "dma", "fmt"):
        # nocon=1：消费者已停（关机/未连），生产者主动不做 GPU 工作；这时的
        # 一次性 enc 计数不是"编码失败"，不能算进矩阵判据（55 §7）。
        fails[k] = sum(r.get(k, 0) for r in steady_rows if r.get("nocon", 0) == 0)
    live = [r for r in steady_rows if r.get("nocon", 0) == 0]
    fail_rows = sum(1 for r in live
                    if sum(r.get(k, 0) for k in ("unsup", "enc", "rsp_init", "dma", "fmt")) > 0)
    fail_max = max([sum(r.get(k, 0) for k in ("unsup", "enc", "rsp_init", "dma", "fmt"))
                    for r in live] or [0])
    stats = {"rows": len(live), "fail_rows": fail_rows, "fail_max": fail_max}
    return steady_rows, fails, stats


# ---------------------------------------------------------------- lane 对齐
def read_lanes(paths):
    """从 PLAN= / [host] plan: / [rx] streams: 里取各流 lane。

    返回 (lanes{mv,dp,ui}, source, mismatch_note)。多处来源不一致时以
    plan 为准并把差异写进 note（55 §6：改协议先核对三行 L 值）。
    """
    plan_lanes, rx_lanes = {}, {}
    src = ""
    for path in paths:
        if not os.path.isfile(path):
            continue
        try:
            with open(path, "r", encoding="utf-8", errors="replace") as f:
                text = f.read()
        except OSError:
            continue
        for line in text.splitlines():
            if "PLAN=" in line or "[host] plan:" in line:
                found = PLAN_RE.findall(line)
                if len(found) >= 2:
                    plan_lanes = {m[0]: int(m[-1]) for m in found}
                    src = "plan"
            if "[rx] streams:" in line:
                found = RX_RE.findall(line)
                if len(found) >= 2:
                    rx_lanes = {m[0]: int(m[-1]) for m in found}
                    if not src:
                        src = "rx"
    lanes = plan_lanes or rx_lanes
    note = ""
    if plan_lanes and rx_lanes:
        diff = [k for k in plan_lanes if k in rx_lanes and plan_lanes[k] != rx_lanes[k]]
        if diff:
            fmt = lambda d: "/".join("%s%d" % (k, d[k]) for k in ("mv", "dp", "ui") if k in d)
            note = "LANE MISMATCH plan/rx: plan=%s rx=%s" % (fmt(plan_lanes), fmt(rx_lanes))
    return lanes, src, note


def lane_str(lanes):
    if not lanes:
        return "-"
    return "/".join(("L%d" % lanes[k]) if k in lanes else "?" for k in ("mv", "dp", "ui"))


# ---------------------------------------------------------------- 元数据
def read_meta(run_dir, name):
    meta = {"tag": name}
    path = os.path.join(run_dir, "run_meta.txt")
    if os.path.isfile(path):
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            for line in f:
                line = line.strip()
                if not line or line.startswith("#") or "=" not in line:
                    continue
                k, v = line.split("=", 1)
                meta[k.strip()] = v.strip()
    # 目录名兜底：01_legacy_100 / 05_raw_100
    if "proto" not in meta or "pct" not in meta:
        m = re.match(r"^\d+_([a-z]+)_(\d+)$", name)
        if m:
            meta.setdefault("proto", m.group(1))
            meta.setdefault("pct", m.group(2))
    meta.setdefault("proto", "?")
    meta.setdefault("pct", "?")
    return meta


# ---------------------------------------------------------------- Phase 2
def read_stage(path, skip_s):
    """perf_stage.csv：side,proto,stage,us_per_frame（55 §4）。

    返回 {(side, stage): median_us}；列名容错（us / us_per_frame / value_us）。
    """
    if not os.path.isfile(path):
        return {}
    buckets = {}
    with open(path, "r", encoding="utf-8", errors="replace", newline="") as f:
        rd = csv.DictReader(f)
        if not rd.fieldnames:
            return {}
        fields = [x.strip() for x in rd.fieldnames]
        stage_key = "stage" if "stage" in fields else None
        side_key = "side" if "side" in fields else None
        us_key = next((k for k in ("us_per_frame", "us", "value_us") if k in fields), None)
        t_key = next((k for k in ("t_s", "t") if k in fields), None)
        if stage_key is None or us_key is None:
            return {}
        for raw in rd:
            try:
                if t_key and float(raw.get(t_key) or 0) <= skip_s:
                    continue
                side = (raw.get(side_key) or "?").strip() if side_key else "?"
                stage = (raw.get(stage_key) or "").strip()
                us = float(raw.get(us_key) or 0)
            except (TypeError, ValueError):
                continue
            if stage:
                buckets.setdefault((side, stage), []).append(us)
    return {k: statistics.median(v) for k, v in buckets.items()}


# ---------------------------------------------------------------- 单个 run
def summarize_run(run_dir, skip_s, last):
    name = os.path.basename(os.path.normpath(run_dir))
    meta = read_meta(run_dir, name)

    prod = read_windows(os.path.join(run_dir, "perf_producer.csv"), PROD_COLS)
    cons = read_windows(os.path.join(run_dir, "perf_consumer.csv"), CONS_COLS)
    if prod is None and cons is None:
        return None, ["无 perf_producer.csv / perf_consumer.csv（run 没跑完或 MGPU_LOG_DIR 不对）"]

    # 稳态窗口：消费者有 out 就用 out 过滤；否则退回生产者的 pub。
    # 生产者额外要求 skip_total==0：末窗常落在"关消费者→生产端 skip"的卸载段。
    p_win = steady(prod, "pub_per_s", skip_s, last,
                   pred=lambda r: r.get("skip_total", 0) == 0) if prod else []
    c_win = steady(cons, "out_per_s", skip_s, last) if cons else []
    if cons is not None and not c_win:
        c_win = steady(cons, "batch_per_s", skip_s, last)
    if prod is not None and not p_win:
        p_win = steady(prod, "frames_per_s", skip_s, last)

    warn = []
    if cons is None:
        warn.append("无 perf_consumer.csv：out/s、present 等留空")
    if prod is None:
        warn.append("无 perf_producer.csv：pub/s、work 等留空")

    rec = {
        "tag": name,
        "proto": meta.get("proto", "?"),
        "pct": meta.get("pct", "?"),
        "env": meta.get("env", ""),
        "pub_per_s": med(p_win, "pub_per_s"),
        "frames_per_s": med(p_win, "frames_per_s"),
        "work_p50_us": med(p_win, "work_p50_us"),
        "work_p95_us": med(p_win, "work_p95_us"),
        "wait_p50_us": med(p_win, "wait_p50_us"),
        "acc_p50_us": med(p_win, "acc_p50_us"),
        "skip_total": med(p_win, "skip_total"),
        "out_per_s": med(c_win, "out_per_s"),
        "batch_per_s": med(c_win, "batch_per_s"),
        "present_ms": med(c_win, "present_ms"),
        "prep_ms": med(c_win, "prep_ms"),
        "submit_ms": med(c_win, "submit_ms"),
        "idle_ms": med(c_win, "idle_ms"),
        "acq_per_s": med_rate(c_win, cons) if c_win and cons else None,
        "starve": med(c_win, "starve"),
        "drainfail": med(c_win, "drainfail"),
        "pairmiss": med(c_win, "pairmiss"),
        "n_win": len(c_win) if c_win else len(p_win),
    }

    logs = [os.path.join(run_dir, "harness_consumer.log"),
            os.path.join(run_dir, "xess_mfg_producer.log")]
    lanes, lane_src, lane_note = read_lanes(logs)
    rec["lanes"] = lane_str(lanes)
    rec["lane_src"] = lane_src
    rec["expect_lanes"] = meta.get("expect_lanes", "")
    if lane_note:
        warn.append(lane_note)
    if rec["expect_lanes"] and lanes:
        got = "/".join(str(lanes[k]) for k in ("mv", "dp", "ui") if k in lanes)
        if got != rec["expect_lanes"]:
            warn.append("LANE MISMATCH expect=%s got=%s（bat 可能内部 set 覆盖了 env）"
                        % (rec["expect_lanes"], got))

    m_rows, fails, m_stats = read_metrics(os.path.join(run_dir, "xess_mfg_producer.log"), skip_s)
    rec["fail_sum"] = sum(fails.values()) if m_rows else None
    rec["fail_rows"] = m_stats.get("fail_rows") if m_rows else None
    rec["fail_max"] = m_stats.get("fail_max") if m_rows else None
    rec["live_rows"] = m_stats.get("rows") if m_rows else None
    rec["fail_detail"] = ",".join("%s=%d" % (k, v) for k, v in fails.items() if v) or "-"
    rec["slot_max_us"] = med(m_rows, "slot_max")
    rec["dma_max_us"] = med(m_rows, "dma_max")
    rec["tot_max_us"] = med(m_rows, "tot_max")
    rec["rec_avg_us"] = med(m_rows, "rec_avg")

    b_mv, b_dp, b_h = med(m_rows, "b_mv"), med(m_rows, "b_dp"), med(m_rows, "b_h")
    if b_mv is not None and rec["pub_per_s"]:
        frame_bytes = (b_mv or 0) + (b_dp or 0) + (b_h or 0)
        rec["bytes_frame"] = frame_bytes
        rec["bw_layout_gbs"] = frame_bytes * rec["pub_per_s"] / 1e9
    else:
        rec["bytes_frame"] = None
        rec["bw_layout_gbs"] = None

    rec["stage"] = read_stage(os.path.join(run_dir, "perf_stage.csv"), skip_s)
    if not rec["stage"]:
        warn.append("无 perf_stage.csv：Phase 2 各环节 µs 留空（见 55 §4）")

    if rec["fail_sum"]:
        warn.append("fail 累计：%s（%d/%d 帧有失败，单帧最多 %d）"
                    % (rec["fail_detail"], rec["fail_rows"], rec["live_rows"], rec["fail_max"]))
    return rec, warn


# ---------------------------------------------------------------- 输出
STAGE_P = ("enc_mv", "enc_dp", "enc_h")
STAGE_C = ("dec_mv", "dec_dp", "dec_patch")


def fnum(v, nd=1, dash="-"):
    if v is None:
        return dash
    return ("%." + str(nd) + "f") % v


def pct_label(p):
    s = str(p)
    return "auto" if s.lower() == "auto" else s + "%"


def _stage(rec, side, name):
    return rec["stage"].get((side, name))


def print_table(recs):
    print("=== 55 perf matrix（丢前 10s，后 3 窗中位数；`-` = Phase 2 尚无埋点）===")
    print()
    print("| # | proto | pct | lanes | out/s | pub/s | mv_seg | dp_seg | tail_seg | dma_us "
          "| wait_p50 | work_p50 | work_p95 | BW GB/s |")
    print("|---|---|---|---|---|---|---|---|---|---|---|---|---|---|")
    for i, r in enumerate(recs, 1):
        enc = [fnum(_stage(r, "P", n), 0) for n in ("enc_mv", "enc_dp", "enc_tail")]
        dma = fnum(_stage(r, "P", "dma"), 0)
        ws = _stage(r, "P", "wait_slot")
        wslot = fnum(ws if ws is not None else r["wait_p50_us"], 0)
        print("| %d | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s |" % (
            i, r["proto"], pct_label(r["pct"]), r["lanes"],
            fnum(r["out_per_s"]), fnum(r["pub_per_s"]),
            enc[0], enc[1], enc[2], dma, wslot,
            fnum(r["work_p50_us"], 0), fnum(r["work_p95_us"], 0),
            fnum(r["bw_layout_gbs"], 2)))
    print()
    print("| # | proto | pct | dec_mv | dec_dp | dec_patch | present_gpu | present_ms "
          "| prep | submit | fence_wait | acq/pub | starve | drainfail |")
    print("|---|---|---|---|---|---|---|---|---|---|---|---|---|---|")
    for i, r in enumerate(recs, 1):
        dec = [fnum(_stage(r, "C", n), 0) for n in STAGE_C]
        pgpu = fnum(_stage(r, "C", "present_gpu"), 0)
        fw = fnum(_stage(r, "C", "fence_wait"), 0)
        ratio = (r["acq_per_s"] / r["pub_per_s"]
                 if r["acq_per_s"] is not None and r["pub_per_s"] else None)
        print("| %d | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s |" % (
            i, r["proto"], pct_label(r["pct"]), dec[0], dec[1], dec[2], pgpu,
            fnum(r["present_ms"], 2), fnum(r["prep_ms"], 2), fnum(r["submit_ms"], 2),
            fw, fnum(ratio, 2), fnum(r["starve"], 0), fnum(r["drainfail"], 0)))
    print()
    print("GPU 分段（P=按帧；C=按批，k 帧/批）：")
    print("| # | proto | pct | mv_seg | dp_seg | tail_seg | conv | dec_up2 | hud | pres_copy | pres_exec |")
    print("|---|---|---|---|---|---|---|---|---|---|---|")
    for i, r in enumerate(recs, 1):
        vals = [fnum(_stage(r, "P", n), 0) for n in ("enc_mv", "enc_dp", "enc_tail")]
        vals += [fnum(_stage(r, "C", n), 0) for n in ("conv", "dec_up2", "hud", "pres_copy", "pres_exec")]
        print("| %d | %s | %s | %s |" % (i, r["proto"], pct_label(r["pct"]), " | ".join(vals)))
    print()
    print("注：BW 用**布局字节**(b_mv+b_dp+b_h)×pub/s；实测三条协议线上都是整块拷贝（fr 固定")
    print("    258 words/tile、legacy 264、raw 4B/px），压缩没有减少跨卡字节（55 §8.3）。")
    print("    P 段 = MV/DP/尾段 的 GPU 时间：legacy/fr 是编码，raw 是 tex→buffer 拷贝，rs=0；")
    print("    C 段按**批**（k 帧）计：conv=色彩转换、dec_up2=解码+上采样、pres_exec=XeFG。")
    print("    fail/延迟红线：fail 应 0；slot_max<200us、dma_max<500us（46 §4）。")


CSV_COLS = ["tag", "proto", "pct", "lanes", "expect_lanes", "env",
            "out_per_s", "pub_per_s", "frames_per_s", "batch_per_s",
            "work_p50_us", "work_p95_us", "wait_p50_us", "acc_p50_us", "skip_total",
            "present_ms", "prep_ms", "submit_ms", "idle_ms",
            "acq_per_s", "starve", "drainfail", "pairmiss",
            "bytes_frame", "bw_layout_gbs",
            "fail_sum", "fail_detail", "fail_rows", "fail_max", "live_rows",
            "slot_max_us", "dma_max_us", "tot_max_us",
            "rec_avg_us", "n_win",
            "p_enc_mv_us", "p_enc_dp_us", "p_enc_tail_us",
            "c_conv_us", "c_dec_up2_us", "c_hud_us", "c_pres_copy_us", "c_pres_exec_us"]

STAGE_COLS = {
    "p_enc_mv_us": ("P", "enc_mv"), "p_enc_dp_us": ("P", "enc_dp"),
    "p_enc_tail_us": ("P", "enc_tail"),
    "c_conv_us": ("C", "conv"), "c_dec_up2_us": ("C", "dec_up2"),
    "c_hud_us": ("C", "hud"), "c_pres_copy_us": ("C", "pres_copy"),
    "c_pres_exec_us": ("C", "pres_exec"),
}


def write_csv(path, recs):
    with open(path, "w", encoding="utf-8", newline="") as f:
        w = csv.writer(f)
        w.writerow(CSV_COLS)
        for r in recs:
            row = []
            for c in CSV_COLS:
                v = r["stage"].get(STAGE_COLS[c]) if c in STAGE_COLS else r.get(c)
                row.append("" if v is None else (("%.2f" % v) if isinstance(v, float) else v))
            w.writerow(row)


def write_md(path, recs):
    with open(path, "w", encoding="utf-8") as f:
        old = sys.stdout
        sys.stdout = f
        try:
            print_table(recs)
        finally:
            sys.stdout = old


def main():
    ap = argparse.ArgumentParser(description="55 矩阵汇总：runs/ -> §5 表 + CSV")
    ap.add_argument("runs_dir", help="run_matrix.sh 输出的目录（每个子目录一个 run）")
    ap.add_argument("--skip-s", type=float, default=10.0, help="丢弃前 N 秒窗口（默认 10）")
    ap.add_argument("--last", type=int, default=3, help="取最后 N 个稳态窗口（默认 3）")
    ap.add_argument("--csv", help="把逐 run 汇总写成 CSV")
    ap.add_argument("--md", help="把 §5 表另存为 Markdown")
    ap.add_argument("--quiet", action="store_true", help="不打印逐 run 警告")
    args = ap.parse_args()

    if not os.path.isdir(args.runs_dir):
        print("[err] 不是目录：%s" % args.runs_dir, file=sys.stderr)
        return 2
    tags = sorted(d for d in os.listdir(args.runs_dir)
                  if os.path.isdir(os.path.join(args.runs_dir, d)))
    if not tags:
        print("[err] %s 下没有 run 子目录" % args.runs_dir, file=sys.stderr)
        return 2

    recs = []
    for tag in tags:
        rec, warn = summarize_run(os.path.join(args.runs_dir, tag), args.skip_s, args.last)
        if rec is None:
            if not args.quiet:
                print("[warn] %-20s %s" % (tag, "; ".join(warn)), file=sys.stderr)
            continue
        recs.append(rec)
        if not args.quiet:
            for w in warn:
                print("[warn] %-20s %s" % (tag, w), file=sys.stderr)

    if not recs:
        print("[err] 没有任何可用 run", file=sys.stderr)
        return 1

    print_table(recs)
    if args.csv:
        write_csv(args.csv, recs)
        print("\n[ok] CSV -> %s" % args.csv)
    if args.md:
        write_md(args.md, recs)
        print("[ok] Markdown -> %s" % args.md)
    return 0


if __name__ == "__main__":
    sys.exit(main())
