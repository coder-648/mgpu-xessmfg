#!/usr/bin/env python3
"""windows.jsonl 离线分析：把「输出均匀吗」拆成一张可判定的表。

为什么需要它：`windows.jsonl` 里 `M6_q_meas` / `M8_alt` / `M5_hold1..5p` 是三种
不同口径，而交接文档里 Q1/Q5/Q7 都需要「按 k 分组 + 看 hold 分布 + 把换档窗
单列」。`jq` 一行做不到这三件事，手算最容易把换档窗混进稳态。

它做什么：

  1. 按 `k` 分组统计稳态窗口；换档窗（k 变化 / `K_k_switches` 增长 / 首窗）
     自动剔除并单列 —— Q5。
  2. 用实测输入间隔 `T` 预测批次间距 `s = m·T/V`，给出
       q_pred_slots = |s − round(s)| / s      （与 `QMeasured()` 同口径：批次间距）
       q_pred_doc   = |1 − R/(k·f)|           （DYNAMIC_CADENCE §12.2，仅 m=1 有意义）
       期望 hold 直方图 {floor(s): 1−frac, ceil(s): frac}
     并与 `M5_hold*` 实测对照 —— Q1。
  3. `q_meas≈0` 但 hold 不是单值时报 WARN —— Q7（整数间距不等于均匀）。
  4. 颜色捕获冻结（`I_dup_ratio > 0.5`）直接把该窗判为不可用。

用法：
    python3 dynamic_frame/scripts/analyze_windows.py <metrics_dir | windows.jsonl>
        [--run-json PATH] [--no-pred] [--include-switch] [--tol 5] [--json]

判读：
    * steady 表：**hold 分布**才是「均匀」的答案；`q_meas` 只回答「有没有非整数间距」。
    * predict 表：`q_pred_slots` 与 hold 预测都该贴近实测。三个判定：
        PASS   —— 实测 hold 分布落在预测的 ±tol 个百分点内
        JITTER —— 主导桶一致但比例偏：外溢来自抖动/相位（Q3/Q9），不是模型错。
                  presenter 模式下批次间距由 tick 决定（s ≡ k 恒等），这是常态
        FAIL   —— 主导桶都不一样：T/V 模型或 m/k 口径真的错了，先查口径
    * `q_pred_doc` 是文档 §12.2 的 `|1 − R/(k·f)|`（超供/欠供口径），只在 m=1 时
      与批次间距同义；35 fps/120 Hz 它给 14.3%，而 `q_pred_slots` 给 12.5%
      —— 两者不是同一个量，判决只用 `q_pred_slots` / hold 分布。
"""
import argparse
import json
import os
import statistics
import sys

HOLD_KEYS = ["M5_hold1", "M5_hold2", "M5_hold3", "M5_hold4", "M5_hold5p"]
LEDGER = ["coast", "onex", "pair_miss", "degraded", "slot_drop", "gap", "reset"]


def num(row, key, default=0.0):
    """JSON 里的 null（NaN 被 writer 写成 null）按 default 处理。"""
    v = row.get(key, default)
    if v is None:
        return float(default)
    try:
        return float(v)
    except (TypeError, ValueError):
        return float(default)


def load_windows(path):
    rows, bad = [], 0
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            try:
                rows.append(json.loads(line))
            except json.JSONDecodeError:
                bad += 1
    rows.sort(key=lambda r: num(r, "t_ms"))
    return rows, bad


def load_run_json(path):
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            return json.load(f)
    except (OSError, json.JSONDecodeError):
        return None


def resolve(path):
    """接受 metrics 目录或 windows.jsonl 本身；返回 (windows_path, run_json_path)。"""
    if os.path.isdir(path):
        return (os.path.join(path, "windows.jsonl"), os.path.join(path, "run.json"))
    return (path, os.path.join(os.path.dirname(os.path.abspath(path)), "run.json"))


def switch_marks(rows):
    """给每个窗口一个「为什么它不是稳态样本」的标记（空字符串 = 稳态）。

    只按 **k 是否变化** 判定（含相邻窗），因为 `K_k_switches` 在 `last_k == 0` 时
    也会 +1（首次决策），拿它当剔除依据会把整片稳态窗误伤掉 —— 2026-11-28 实测
    `20261128-001911`：K_k_switches 从 0→1 但 k 一直是 3，mean_vb 精确 3.000。
    """
    marks = []
    n = len(rows)
    for i, r in enumerate(rows):
        why = []
        k = r.get("k")
        if i == 0:
            why.append("first")
        if i > 0 and rows[i - 1].get("k") != k:
            why.append("k changed")
        if i + 1 < n and rows[i + 1].get("k") != k:
            why.append("k changes next")
        if why:
            sw = num(r, "K_k_switches")
            if i > 0 and sw > num(rows[i - 1], "K_k_switches"):
                why.append("switch counted")
        marks.append(" / ".join(why))
    return marks


def holds_of(rows):
    """把若干窗口的 hold 计数加起来，返回 ({整数间距: 计数}, 总数)。

    `M5_hold5p` 是「>=5」的兜底桶；它没有确切间距，所以只计数不预测。
    """
    counts = {}
    total = 0
    for r in rows:
        for idx, key in enumerate(HOLD_KEYS):
            c = int(num(r, key))
            if c <= 0:
                continue
            counts[idx + 1] = counts.get(idx + 1, 0) + c
            total += c
    return counts, total


def batched_ledger(rows, name):
    """P4 的 per1k 是逐窗口的；聚合必须按该窗输出张数加权。"""
    wsum = 0.0
    out_sum = 0.0
    for r in rows:
        out = num(r, "P4_outputs")
        if out <= 0:
            continue
        wsum += num(r, "P4_%s_per1k" % name) * out
        out_sum += out
    return (wsum / out_sum) if out_sum > 0 else 0.0


def num_sum(rows, key):
    return sum(num(r, key) for r in rows)


def mean_of(rows, key):
    vals = [num(r, key) for r in rows if r.get(key) is not None]
    return statistics.fmean(vals) if vals else 0.0


def median_of(rows, key):
    vals = [num(r, key) for r in rows if r.get(key) is not None]
    return statistics.median(vals) if vals else 0.0


def refresh_of(rows, run):
    for r in rows:
        hz = num(r, "refresh_hz")
        if hz > 0:
            return hz
    if run:
        hz = num(run.get("env", {}), "refresh_hz")
        if hz > 0:
            return hz
    return 0.0


def predict(T_ms, k, m, R):
    """(m,k) 常量策略下的批次间距模型。返回预测用的全部中间量。

    s = m·T/V：一个批次吃掉 m 个输入帧，占 m·T 毫秒 = m·T/V 个刷新。
    这就是 `OutputCadence::Add()` 吃到的样本，所以 q_pred 用同一口径。
    """
    out = {"ok": False}
    if T_ms <= 0 or R <= 0 or m <= 0:
        return out
    V = 1000.0 / R
    s = m * T_ms / V
    r = int(s + 0.5)
    lo = int(s)                        # floor
    frac = s - lo
    hist = {lo: 1.0 - frac}
    if frac > 1e-9:
        hist[lo + 1] = hist.get(lo + 1, 0.0) + frac
    f_in = 1000.0 / T_ms
    out.update({
        "ok": True,
        "V_ms": V,
        "s_vb": s,
        "round_vb": r,
        "q_pred_slots": abs(s - r) / s,
        # 文档 §12.2 的「超供/欠供」口径：只有 m=1 时它与批次间距同义。
        "q_pred_doc": (abs(1.0 - R / (k * f_in)) if m == 1 and k > 0 and f_in > 0 else None),
        "hold_hist": {int(h): p for h, p in hist.items()},
        "fps_in": f_in,
    })
    return out


def aggregate(rows, R, tol):
    """把同一 k 的稳态窗口合成一条记录（含预测与判定）。"""
    batches = int(num_sum(rows, "M1_batches"))
    win_s = num_sum(rows, "win_s")
    m = int(num(rows[0], "m", 1) or 1)
    k = int(num(rows[0], "k", 0))
    # 每个批次覆盖 m 个输入帧，所以 T = 窗口秒 / (批次数 / m)
    frames_in = batches / float(m) if m > 0 else batches
    T_ms = (1000.0 * win_s / frames_in) if frames_in > 0 else 0.0

    # 2026-11-28：延迟（T3 = 捕获→呈现，我们能控的那半段）与控制面镜像。
    # 旧数据没有这些字段 -> 全 None，报告里只是不显示。
    t3_50 = median_of(rows, "T3_pub_to_present_p50_us")
    t3_95 = median_of(rows, "T3_pub_to_present_p95_us")
    bp_us = median_of(rows, "K_bp_wait_us")
    f_cap = median_of(rows, "K_f_cap_hz")
    kd = median_of(rows, "K_kernel_depth")
    fg_off = median_of(rows, "K_fg_off")
    # waitShare = 我们让游戏等的时间 / 游戏帧间隔（OptiScaler 的判据，>0.15 = 我们在限流）
    wait_share = None
    if bp_us is not None and T_ms > 0.0:
        wait_share = (bp_us / 1000.0) / T_ms

    # 2026-11-28：V3（我们的 GPU 时间）/ F6（present 状态）/ M10（DXGI 计数）/ V4（运动能量）
    gpu_ours = median_of(rows, "G1_ours_gpu_ms")
    gpu_ours_max = max([num(r, "G1_ours_gpu_max") for r in rows] or [0.0])
    status_ok = num_sum(rows, "F6_status_ok")
    status_frames = num_sum(rows, "F6_frames_presented")
    status_bad = sum(num_sum(rows, "F6_status_%s" % n) for n in
                     ("old_driver", "too_few_frames", "id_mismatch", "missing_status",
                      "size_mismatch", "other", "code1"))
    pc_delta = num_sum(rows, "M10_presentcount_delta")
    rc_delta = num_sum(rows, "M10_refreshcount_delta")
    mv_samples = num_sum(rows, "V4_mv_samples")
    mv_mag = median_of(rows, "V4_mv_mag")

    counts, total = holds_of(rows)
    if total <= 0:
        total = batches
    measured = {h: (c / float(total) if total else 0.0) for h, c in counts.items()}

    pred = predict(T_ms, k, m, R)
    T_in_ms = mean_of(rows, "I_game_ms")
    # 节拍：|C/k − f|。两种口径 —— 实测（credit 塑形后的输入率）与自由（probe）。
    f_in_meas = (1000.0 / T_in_ms) if T_in_ms > 0.5 else 0.0
    beat_meas = (abs(R / float(k) - f_in_meas)
                 if (R > 30.0 and k >= 2 and f_in_meas > 1.0) else None)
    pfree = median_of(rows, "K_probe_free_hz")
    beat_free = (abs(R / float(k) - pfree)
                 if (R > 30.0 and k >= 2 and pfree > 0.5) else None)
    cmp = None
    if pred.get("ok"):
        keys = set(pred["hold_hist"]) | set(measured)
        deltas = {h: (measured.get(h, 0.0) - pred["hold_hist"].get(h, 0.0)) * 100.0
                  for h in sorted(keys)}
        worst = max(deltas.values(), key=abs) if deltas else 0.0
        dom_pred = max(pred["hold_hist"], key=pred["hold_hist"].get)
        dom_meas = max(measured, key=measured.get) if measured else dom_pred
        if dom_pred != dom_meas:
            # 主导桶都不一样：说明 T/V 模型或 m/k 口径真的错了，不是抖动。
            verdict = "FAIL"
        elif abs(worst) <= tol:
            verdict = "PASS"
        else:
            # 主导桶对、比例偏：外溢来自抖动/相位（presenter 模式下 s ≡ k 恒等）。
            verdict = "JITTER"
        cmp = {
            "deltas_pp": deltas,
            "worst_pp": worst,
            "verdict": verdict,
            "dom_pred": int(dom_pred),
            "dom_meas": int(dom_meas),
            "spill_pct": (1.0 - max(measured.values())) * 100.0 if measured else 0.0,
        }

    return {
        "t3_p50_us": t3_50, "t3_p95_us": t3_95, "bp_wait_us": bp_us,
        "wait_share": wait_share, "ctrl_f_cap_hz": f_cap, "kernel_depth": kd,
        "gpu_ours_ms": gpu_ours, "gpu_ours_max": gpu_ours_max,
        "f6_ok": status_ok, "f6_frames": status_frames, "f6_bad": status_bad,
        "pc_delta": pc_delta, "rc_delta": rc_delta,
        "mv_samples": mv_samples, "mv_mag": mv_mag,
        "fg_off": fg_off,
        "k": k,
        "m": m,
        "n_win": len(rows),
        "batches": batches,
        "T_ms": T_ms,
        "T_in_ms": T_in_ms,
        "q_meas_med": median_of(rows, "M6_q_meas"),
        "q_meas_max": max([num(r, "M6_q_meas") for r in rows] or [0.0]),
        "cv_med": median_of(rows, "M7_cv"),
        "alt": int(num_sum(rows, "M8_alt")),
        "alt_per1k": (1000.0 * num_sum(rows, "M8_alt") / batches) if batches else 0.0,
        "alt_run": int(max([num(r, "M8_run") for r in rows] or [0])),
        "mean_vb": mean_of(rows, "M1_mean_vb"),
        "holds": {h: counts.get(h, 0) for h in range(1, 6)},
        "hold_pct": {h: measured.get(h, 0.0) for h in range(1, 6)},
        "short": int(num_sum(rows, "M9_short")),
        "budget_err": int(num_sum(rows, "M4_budget_err")),
        "miss": int(num_sum(rows, "M3_emitted_miss")),
        "ledger_per1k": {name: batched_ledger(rows, name) for name in LEDGER},
        "xn": mean_of(rows, "F_xn"),
        "total_ms": mean_of(rows, "P_total_ms"),
        "present_ms": mean_of(rows, "P_present_ms"),
        "load_pct": mean_of(rows, "P_load_pct"),
        "dup_ratio": mean_of(rows, "I_dup_ratio"),
        # 节拍（DESIGN_CLEAN_SLATE §2.8）：|C/k − f|，与实现机制无关
        "beat_meas_hz": beat_meas,
        "beat_free_hz": beat_free,
        "probe_free_hz": pfree,
        # R 组（渲染卡侧）：老数据没有这些字段 → 0，下面的输出会自动跳过
        "L_p25": median_of(rows, "R1_gpu_3d_p25"),
        "L_p50": median_of(rows, "R1_gpu_3d_p50"),
        "L_sum_p25": median_of(rows, "R13_gpu_3d_sum_p25"),
        "f_cap_sum_hz": median_of(rows, "R13_f_cap_sum_hz"),
        "probe_Lmax_p50": median_of(rows, "R14_probe_Lmax_p50"),
        "probe_Lsum_p50": median_of(rows, "R14_probe_Lsum_p50"),
        "probe_samples": int(num_sum(rows, "R15_probe_samples")),
        "copy_max": max([num(r, "R2_gpu_copy_max") for r in rows] or [0.0]),
        "c_in_ms": median_of(rows, "R6_c_in_ms"),
        "f_cap_hz": median_of(rows, "R7_f_cap_hz"),
        "vram_used_mb": median_of(rows, "R3_vram_used_mb"),
        "vram_budget_mb": median_of(rows, "R4_vram_budget_mb"),
        "vram_nonlocal_mb": max([num(r, "R5_vram_nonlocal_mb") for r in rows] or [0.0]),
        "cpu_bound_wins": sum(1 for r in rows if num(r, "R11_cpu_bound") >= 1),
        "rs_samples": int(num_sum(rows, "R12_rs_samples")),
        "clock_mhz": median_of(rows, "R8_clock_mhz"),
        "temp_c": max([num(r, "R9_temp_c") for r in rows] or [0.0]),
        "power_w": median_of(rows, "R10_power_w"),
        "pred": pred,
        "cmp": cmp,
    }


def collect_warnings(steady, switch_rows, bad_lines):
    out = []
    if bad_lines:
        out.append("windows.jsonl 有 %d 行不是合法 JSON（已跳过）" % bad_lines)
    for s in steady:
        if s["dup_ratio"] > 0.5:
            out.append("k=%d：I_dup_ratio=%.2f —— 颜色捕获在被复制，run 不可用"
                       % (s["k"], s["dup_ratio"]))
        distinct = sum(1 for c in s["holds"].values() if c > 0)
        minority = 1.0 - max(s["hold_pct"].values() or [1.0])
        is_jitter = bool(s["cmp"] and s["cmp"]["verdict"] == "JITTER")
        if distinct > 1 and minority >= 0.05 and not is_jitter \
                and s["q_meas_max"] <= 0.0005:
            out.append("k=%d：q_meas≈0 但 hold 有 %d 种取值、外溢 %.1f%% —— "
                       "整数间距不等于均匀（Q7），同时看 alt/1k=%.1f"
                       % (s["k"], distinct, minority * 100.0, s["alt_per1k"]))
        if s["cmp"] and s["cmp"]["verdict"] == "FAIL":
            out.append("k=%d：主导桶不一致（模型说 %dvb、实测 %dvb）—— T/V 或 m/k 口径错了，"
                       "先查口径再怀疑控制律"
                       % (s["k"], s["cmp"]["dom_pred"], s["cmp"]["dom_meas"]))
        if is_jitter:
            out.append("k=%d：s=%.3f 与整数只差 %.2f%%（模型只预测单桶），实测仍有 %.1f%% "
                       "外溢（q_meas=0、alt/1k=%.1f）—— 模型没错，外溢来自抖动/相位（Q3/Q9）"
                       % (s["k"], s["pred"]["s_vb"],
                          s["pred"]["q_pred_slots"] * 100.0, s["cmp"]["spill_pct"],
                          s["alt_per1k"]))
        if s["ledger_per1k"].get("gap", 0.0) >= 1.0:
            out.append("k=%d：gap=%.1f/1k —— 有发布空洞，稳态结论不可比（A1 reset 会跟着来）"
                       % (s["k"], s["ledger_per1k"]["gap"]))
    if switch_rows:
        out.append("%d 个换档窗已从稳态剔除（Q5）；看瞬态用 switch 表"
                   % len(switch_rows))
    return out


def fmt_hold_pct(hp):
    return " ".join("%5.1f" % (hp.get(h, 0.0) * 100.0) for h in range(1, 6))


def report_text(info, steady, switch_rows, warnings, tol, show_pred):
    print("== run ==")
    for key in ("file", "run_json", "windows", "span_s", "refresh_hz", "k_values",
                "expect", "args"):
        if key in info:
            print("  %-10s %s" % (key, info[key]))
    print()

    if not steady:
        print("（没有稳态窗口：全被判为换档窗。用 --include-switch 合在一起看。）")
        for w in warnings:
            print("  - %s" % w)
        return

    print("== steady state（换档窗已剔除）==")
    print("  k  m  win  batches   T_ms   s_vb  q_meas med/max    alt/1k  miss  "
          "coast/1k gap/1k  total_ms load%")
    for s in steady:
        s_vb = s["pred"].get("s_vb", float("nan"))
        print("  %d  %d  %3d  %7d  %6.2f  %5.2f  %.5f/%.5f  %6.1f  %4d  "
              "%8.2f %6.2f  %8.2f %5.1f"
              % (s["k"], s["m"], s["n_win"], s["batches"], s["T_ms"], s_vb,
                 s["q_meas_med"], s["q_meas_max"], s["alt_per1k"], s["miss"],
                 s["ledger_per1k"]["coast"], s["ledger_per1k"]["gap"],
                 s["total_ms"], s["load_pct"]))
    print()
    print("  hold 分布（% of batches）：1vb .. >=5vb")
    for s in steady:
        single = sum(1 for c in s["holds"].values() if c > 0) == 1
        print("  k=%d  %s   (n=%d, 单值=%s)"
              % (s["k"], fmt_hold_pct(s["hold_pct"]), s["batches"],
                 "是" if single else "否"))
    print()
    # 节拍：波动与面板节拍的差（DESIGN_CLEAN_SLATE §2.8）。>2 Hz 运动中可见。
    if any(s["beat_free_hz"] is not None for s in steady):
        print("  节拍 beat_hz = |C/k − f|（>2 Hz 在运动画面里可见；<1 Hz 基本无感）")
        for s in steady:
            bf = s["beat_free_hz"]
            bm = s["beat_meas_hz"]
            print("    k=%d  f_free=%.2f → beat_free=%.2f Hz%s   "
                  "f_meas=%.2f → beat_meas=%s"
                  % (s["k"], s["probe_free_hz"], bf if bf is not None else 0.0,
                     "" if bf is None or bf < 2.0 else "  <== 可见",
                     (1000.0 / s["T_in_ms"]) if s["T_in_ms"] > 0.5 else 0.0,
                     ("%.2f Hz" % bm) if bm is not None else "-"))
        print()

    if any(s["rs_samples"] > 0 or s["L_p25"] > 0.0 for s in steady):
        # ---- 2026-11-28：present 状态与 DXGI 计数交叉验证 ----
        if any(s_.get("f6_frames") or s_.get("pc_delta") for s_ in steady):
            print("== present status（XeFG 有没有静默吞掉插值帧）与 DXGI 计数 ==")
            print("  k   ok   bad   frames_presented   DXGI_PresentCount   SyncRefreshCount   flips/batch")
            for s_ in steady:
                fb = (float(s_.get("f6_frames") or 0) / s_["batches"]) if s_.get("batches") else 0.0
                print("  %d  %4d  %4d  %16d  %18d  %16d  %12.2f" % (
                    s_["k"], int(s_.get("f6_ok") or 0), int(s_.get("f6_bad") or 0),
                    int(s_.get("f6_frames") or 0), int(s_.get("pc_delta") or 0),
                    int(s_.get("rc_delta") or 0), fb))
            print("  读法：bad>0 = 库在报错（看事件流里的具体状态码）；")
            print("        flips/batch 应≈k（XeFG 说它每批出了几张）；DXGI_PresentCount 每次 Present 只 +1，")
            print("        两者不一致是正常的（批次内的另外 k-1 张走库内部路径），但它应当**稳定**。")
            print()

        # ---- 2026-11-28：延迟与控制面（只有新数据才有这些字段）----
        if any((s_.get("t3_p50_us") or 0) > 0 or (s_.get("bp_wait_us") or 0) > 0
               for s_ in steady):
            print("== latency & control（T3 = 捕获→呈现，我们能控的那半段）==")
            print("  k  T3_p50_ms  T3_p95_ms  bp_wait_ms  waitShare  f_cap_hz  kernel_d  fg"
                  "   G1_gpu_ms  mv_mag")
            for s_ in steady:
                def f1(v, spec="%.1f", none="-"):
                    return none if v is None else spec % v
                print("  %d  %8s  %8s  %10s  %9s  %8s  %8s  %s  %9s  %8s" % (
                    s_["k"],
                    f1(None if s_.get("t3_p50_us") is None else s_["t3_p50_us"] / 1000.0),
                    f1(None if s_.get("t3_p95_us") is None else s_["t3_p95_us"] / 1000.0),
                    f1(None if s_.get("bp_wait_us") is None else s_["bp_wait_us"] / 1000.0),
                    f1(s_.get("wait_share"), "%.2f"),
                    f1(s_.get("ctrl_f_cap_hz")),
                    f1(s_.get("kernel_depth"), "%.0f"),
                    "off" if (s_.get("fg_off") or 0) > 0.5 else "on",
                    f1(s_.get("gpu_ours_ms"), "%6.2f"),
                    f1(s_.get("mv_mag"), "%.4f")))
            print("  读法：T3 是我们能控的那半段（捕获→Present）；waitShare >0.15 表示我们在限流")
            print("        （OptiScaler 的判据，0.4-0.5 实测=节流中，0.1=游戏自己是瓶颈）。")
            print("        kernel_d 是阶段 A 的深度硬边界（0=关）；fg=off 表示走 1x。")
            print()

        print("== render side（R 组：渲染卡的利用率/容量）==")
        print("  k   L_p25   L_p50   copy   c_in_ms  f_cap_hz  VRAM used/budget  "
              "non-local  clock  temp  power  cpu_bound")
        for s in steady:
            print("  %d  %6.3f  %6.3f  %5.3f  %7.2f  %8.1f  %6.0f/%-6.0f  %6.0f MB  "
                  "%5.0f  %3.0fC  %3.0fW  %d/%d"
                  % (s["k"], s["L_p25"], s["L_p50"], s["copy_max"], s["c_in_ms"],
                     s["f_cap_hz"], s["vram_used_mb"], s["vram_budget_mb"],
                     s["vram_nonlocal_mb"], s["clock_mhz"], s["temp_c"], s["power_w"],
                     s["cpu_bound_wins"], s["n_win"]))
        print()
        print("  读法：L_p25 是保守侧的渲染占用；f_cap_hz = f_t/L_p25 只会低估容量。")
        print("        cpu_bound>0 且 L 低 = 帧率不是 GPU 决定的（CPU 或外部限帧）。")
        print("        VRAM 接近 budget、non-local 不为 0 → 正在换页（P1 类故障的先兆）。")
        if any(s["L_sum_p25"] > 0.0 or s["probe_samples"] > 0 for s in steady):
            print("  诊断列：L_sum = 3D+HighPriority3D 之和（判 max 是否少算）；")
            print("          probe_L = 放开 credit 那 350 ms 内的占用（≈100% → GPU 受限）")
            for s in steady:
                print("    k=%d  L_sum_p25=%.3f  f_cap_sum=%.1f Hz  "
                      "probe_L=max %.3f / sum %.3f（%d 个采样）"
                      % (s["k"], s["L_sum_p25"], s["f_cap_sum_hz"],
                         s["probe_Lmax_p50"], s["probe_Lsum_p50"], s["probe_samples"]))
        print()

    if show_pred and any(s["pred"].get("ok") for s in steady):
        print("== predict：T/V 模型 vs 实测 hold（tol=%.1f pp）==" % tol)
        print("  %-1s  %5s  %5s  %5s  %12s  %10s   %-17s  %-17s  %5s  %s"
              % ("k", "T_out", "T_in", "s_vb", "q_pred_slots", "q_pred_doc",
                 "pred hold%", "meas hold%", "worst", "verdict"))
        for s in steady:
            p = s["pred"]
            if not p.get("ok"):
                continue
            pred_str = " ".join("%dvb=%5.1f" % (h, v * 100.0)
                                for h, v in sorted(p["hold_hist"].items()))
            meas_str = " ".join("%dvb=%5.1f" % (h, s["hold_pct"].get(h, 0.0) * 100.0)
                                for h in sorted(p["hold_hist"]))
            doc = "  -    " if p["q_pred_doc"] is None else "%.4f" % p["q_pred_doc"]
            print("  %d  %5.2f  %5.2f  %5.2f  %12.4f  %10s   %-17s  %-17s  %+5.1f  %s"
                  % (s["k"], s["T_ms"], s["T_in_ms"], p["s_vb"], p["q_pred_slots"], doc,
                     pred_str, meas_str,
                     s["cmp"]["worst_pp"] if s["cmp"] else 0.0,
                     s["cmp"]["verdict"] if s["cmp"] else "?"))
        print()
        print("  读法：T_out = win_s/批次数（presenter 模式下它**就是 tick**，s ≡ k 恒等）；")
        print("        T_in  = I_game_ms（游戏自己的 present 间隔）。两者接近说明输入被 credit")
        print("        钉住；差得远说明批次节奏脱离 tick（无 presenter 的到帧即呈现路径）。")
        print("        {floor(s):1-frac, ceil(s):frac} 才是该和 M5_hold* 比的量；")
        print("        q_pred_doc 只对 m=1 有意义（§12.2 的超供/欠供口径）。")
        print()

    if switch_rows:
        print("== switch windows（剔除的 %d 个）==" % len(switch_rows))
        print("  t_s      k  batches  q_meas   hold% (1..>=5vb)                why")
        for r, mark in switch_rows:
            counts, total = holds_of([r])
            total = total or int(num(r, "M1_batches")) or 1
            hp = " ".join("%5.1f" % (counts.get(h, 0) * 100.0 / total)
                          for h in range(1, 6))
            print("  %7.2f  %2d  %7d  %.5f   %s   %s"
                  % (num(r, "t_ms") / 1000.0, int(num(r, "k")),
                     int(num(r, "M1_batches")), num(r, "M6_q_meas"), hp, mark))
        print()

    if warnings:
        print("== warnings ==")
        for w in warnings:
            print("  - %s" % w)


def report_leak(rows):
    """泄漏检查：首 1/3 与末 1/3 的中位数对比。增长 >5%（且 >5 个单位）就标"增长"。"""
    n = len(rows)
    if n < 9:
        return
    third = max(3, n // 3)
    head, tail = rows[:third], rows[-third:]
    fields = [
        ("R3_vram_used_mb", "渲染卡 VRAM MB"),
        ("R5_vram_nonlocal_mb", "渲染卡 nonlocal MB"),
        ("R22_cons_vram_used_mb", "消费卡 VRAM MB"),
        ("R24_cons_vram_nonlocal_mb", "消费卡 nonlocal MB"),
        ("R26_ws_mb", "我们 RSS MB"),
        ("R27_private_mb", "我们 commit MB"),
        ("R28_handles", "句柄数"),
        ("T2_slot_age_max", "环 slot age"),
        ("K_pending", "pending"),
    ]
    avail = [f for f in fields if any(r.get(f[0]) is not None for r in rows)]
    if not avail:
        return
    print("== 泄漏检查（首 1/3 vs 末 1/3，%d 窗）==" % n)
    print("  %-22s %10s %10s %10s   %s" % ("量", "首", "末", "max", "判定"))
    for key, label in avail:
        a = median_of(head, key)
        b = median_of(tail, key)
        mx = max([num(r, key) for r in rows] or [0.0])
        grew = (b - a) > max(5.0, 0.05 * max(a, 1.0))
        print("  %-22s %10.1f %10.1f %10.1f   %s"
              % (label, a, b, mx, "增长 (+%.0f)" % (b - a) if grew else "平"))
    print("  读法：显存/内存单调增长 = 泄漏；'我们 RSS' 涨但两张卡都平 = CPU 侧泄漏。")
    print()


def report_decisions(events_path):
    """决策轨迹（events.jsonl 的 kind=decision）：换档时刻、来源分布、限流判据。

    为什么单独成段：windows.jsonl 只给"每 40 批一个切片"，看不到控制器
    在两次切片之间做了什么（例如 60->45 台阶后它花了多久才升 k）。
    """
    if not os.path.isfile(events_path):
        return
    dec = []
    try:
        with open(events_path, "r", encoding="utf-8", errors="replace") as f:
            for line in f:
                line = line.strip()
                if not line:
                    continue
                try:
                    e = json.loads(line)
                except ValueError:
                    continue
                if e.get("kind") == "decision":
                    dec.append(e)
    except OSError:
        return
    if len(dec) < 2:
        return

    t0, t1 = float(dec[0].get("t_ms", 0)) / 1000.0, float(dec[-1].get("t_ms", 0)) / 1000.0
    print("== decision trace（events.jsonl，每秒一条）==")
    print("  %d 条，覆盖 %.1f s" % (len(dec), max(0.0, t1 - t0)))

    changes = []
    prev = None
    for e in dec:
        k = e.get("k")
        if prev is not None and k != prev:
            changes.append((float(e.get("t_ms", 0)) / 1000.0, prev, k))
        prev = k
    if changes:
        print("  k 变化 %d 次：%s" % (len(changes), " ".join(
            "%.1fs %s->%s" % (t, a, b) for t, a, b in changes[:8])))
    else:
        print("  k 全程不变（无换档）")

    src = {}
    for e in dec:
        src[e.get("src", "?")] = src.get(e.get("src", "?"), 0) + 1
    print("  f_cap 来源：%s" % " ".join("%s:%d" % (k, v) for k, v in sorted(src.items())))

    def med(key):
        v = [float(e[key]) for e in dec if e.get(key) is not None]
        return st.median(v) if v else 0.0

    print("  f_cap 中位 %.1f Hz，pending 中位 %.1f，waitShare 中位 %.2f"
          % (med("f_cap"), med("pending"), med("wait_share")))
    kd = sorted({e.get("kernel_depth", 0) for e in dec})
    fg = sorted({e.get("fg_off", 0) for e in dec})
    print("  kernel_depth %s，fg_off %s" % (kd, fg))
    print()


def main(argv=None):
    ap = argparse.ArgumentParser(description="分析 dynamic_frame 的 windows.jsonl")
    ap.add_argument("path", help="metrics 目录，或 windows.jsonl 本身")
    ap.add_argument("--run-json", default=None, help="显式指定 run.json（默认找同目录）")
    ap.add_argument("--no-pred", action="store_true", help="不打印预测对照")
    ap.add_argument("--include-switch", action="store_true",
                    help="把换档窗也并进稳态统计（默认剔除）")
    ap.add_argument("--tol", type=float, default=5.0,
                    help="hold 分布预测的容差（百分点，默认 5）")
    ap.add_argument("--json", action="store_true", help="输出机器可读的 JSON")
    args = ap.parse_args(argv)

    win_path, run_path = resolve(args.path)
    if not os.path.isfile(win_path):
        sys.exit("找不到 windows.jsonl：%s" % win_path)
    rows, bad = load_windows(win_path)
    if not rows:
        sys.exit("windows.jsonl 是空的：%s" % win_path)
    run_json_path = args.run_json or run_path
    run = load_run_json(run_json_path)
    R = refresh_of(rows, run)

    steady_rows, switch_rows = {}, []
    for r, mark in zip(rows, switch_marks(rows)):
        k = int(num(r, "k"))
        if mark and not args.include_switch:
            switch_rows.append((r, mark))
            continue
        steady_rows.setdefault(k, []).append(r)

    steady = [aggregate(v, R, args.tol) for _, v in sorted(steady_rows.items())]
    warnings = collect_warnings(steady, switch_rows, bad)
    if R <= 0:
        warnings.insert(0, "拿不到 refresh_hz（窗口与 run.json 都没有）—— "
                           "预测与 hold 判定已跳过；用 --run-json 指定")

    if args.json:
        print(json.dumps({
            "windows": win_path,
            "run_json": run_json_path if os.path.isfile(run_json_path) else None,
            "refresh_hz": R,
            "n_windows": len(rows),
            "bad_lines": bad,
            "steady": steady,
            "switch": [{"why": m, "row": r} for r, m in switch_rows],
            "warnings": warnings,
        }, indent=1, ensure_ascii=False))
        return 0

    info = {
        "file": win_path,
        "run_json": run_json_path if os.path.isfile(run_json_path) else "(未找到)",
        "windows": "%d（坏行 %d）" % (len(rows), bad),
        "span_s": "%.1f" % ((num(rows[-1], "t_ms") - num(rows[0], "t_ms")) / 1000.0),
        "refresh_hz": ("%.0f" % R) if R else "(未知)",
        "k_values": " ".join(str(k) for k in sorted(steady_rows)) or "-",
    }
    if run:
        info["expect"] = json.dumps(run.get("expect", {}), ensure_ascii=False)
        info["args"] = run.get("args", "")
    report_text(info, steady, switch_rows, warnings, args.tol, not args.no_pred)
    report_leak(rows)
    ev_path = os.path.join(os.path.dirname(win_path), "events.jsonl")
    report_decisions(ev_path)
    return 0


if __name__ == "__main__":
    sys.exit(main())

