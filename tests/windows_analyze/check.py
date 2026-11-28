#!/usr/bin/env python3
"""analyze_windows.py 的端到端自检：用合成 windows.jsonl 验证三条判据。

为什么用合成夹具：这三条判据（Q1 预测 vs 实测、Q5 换档窗剔除、Q7 q_meas≈0
但 hold 不整齐）都是**离线算术**，不需要真机；把已知答案喂进去，才能确认脚本
没有把口径搞反（尤其是 T 由 win_s/批次数 反推、以及 per1k 要按输出张数加权）。

跑的用例：
  A 60 fps / k=2 稳态         -> 预测 2vb 97.2% / 3vb 2.8%，实测 97.5% 一致
  B 35 fps / k=4 非整除档      -> 预测 3vb 57.1% / 4vb 42.9%；q_meas=0 必须报 Q7
  C k=3 -> k=4 中途换档        -> 换档窗被剔除，稳态按 k 分组
  D 颜色捕获复制（dup=0.9）    -> run 判为不可用
  E 坏行 + gap 账本            -> 坏行计数、gap 告警
"""
import json
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
TOOL = os.path.join(ROOT, "dynamic_frame", "scripts", "analyze_windows.py")

checks = 0
fails = 0


def check(cond, msg):
    global checks, fails
    checks += 1
    print("[ %s ] %s" % ("ok" if cond else "FAIL", msg))
    if not cond:
        fails += 1


def near(a, b, tol):
    return abs(a - b) <= tol


def check_near(actual, want, tol, msg):
    check(near(actual, want, tol), "%s (got %.4f, want %.4f±%.4f)"
          % (msg, actual, want, tol))


def win(**kw):
    row = {
        "t_ms": 0.0, "win_s": 0.676, "frames": 40, "n_frames_total": 0,
        "refresh_hz": 120, "k": 2, "k_max": 4, "m": 1,
        "I_arrival_ms": 16.9, "I_game_ms": 16.9, "I_dup_ratio": 0.0,
        "P_total_ms": 5.0, "P_present_ms": 3.5, "P_load_pct": 29.0,
        "F_xn": 2.0, "K_k_switches": 0, "K_hitches": 0,
        "M5_hold1": 0, "M5_hold2": 39, "M5_hold3": 1, "M5_hold4": 0, "M5_hold5p": 0,
        "M1_batches": 40, "M6_q_meas": 0.0, "M7_cv": 0.01, "M8_alt": 1,
        "M8_run": 39, "M9_short": 0, "M4_budget_err": 0, "M3_emitted_miss": 0,
        "P4_outputs": 80, "P4_coast_per1k": 0.0, "P4_gap_per1k": 0.0,
    }
    row.update(kw)
    return row


def write_case(rows, run=None, bad_lines=0):
    d = tempfile.mkdtemp(prefix="df_win_")
    with open(os.path.join(d, "windows.jsonl"), "w", encoding="utf-8") as f:
        for r in rows:
            f.write(json.dumps(r) + "\n")
        for _ in range(bad_lines):
            f.write("{not json\n")
    if run is not None:
        with open(os.path.join(d, "run.json"), "w", encoding="utf-8") as f:
            json.dump(run, f)
    return d


def run_tool(path, *extra):
    p = subprocess.run([sys.executable, TOOL, path, "--json"] + list(extra),
                       capture_output=True, text=True)
    if p.returncode != 0:
        print(p.stdout)
        print(p.stderr)
        sys.exit("analyzer failed on %s" % path)
    return normalize(json.loads(p.stdout))


def normalize(doc):
    """JSON 会把整数键写成字符串；测试里统一还原成 int。"""
    for s in doc["steady"]:
        s["hold_pct"] = {int(k): v for k, v in s["hold_pct"].items()}
        s["holds"] = {int(k): v for k, v in s["holds"].items()}
        hist = s["pred"].get("hold_hist") or {}
        s["pred"]["hold_hist"] = {int(k): v for k, v in hist.items()}
        if s.get("cmp"):
            s["cmp"]["deltas_pp"] = {int(k): v for k, v in s["cmp"]["deltas_pp"].items()}
    return doc


def steady_by_k(doc):
    return {s["k"]: s for s in doc["steady"]}



def main():
    print("=== A: 60 fps / k=2（应 PASS，无 Q7 告警）===")
    rows_a = [win(t_ms=676.0 * i) for i in range(6)]
    d = write_case(rows_a, run={"env": {"refresh_hz": 120.0}, "expect": {"k": [2, 4]},
                                "args": "--df-presenter"})
    doc = run_tool(d)
    s = steady_by_k(doc)[2]
    check(s["n_win"] == 5, "首窗被剔除（6 -> 5 个稳态窗）")
    check_near(s["T_ms"], 16.9, 0.05, "T 由 win_s/批次数 反推 = 16.9 ms")
    check_near(s["pred"]["s_vb"], 16.9 / (1000.0 / 120.0), 0.01, "s = T/V = 2.028 vb")
    check_near(s["hold_pct"][2], 0.975, 0.002, "实测 hold2 = 97.5%")
    check_near(s["pred"]["hold_hist"][2], 0.9718, 0.005, "预测 hold2 = 97.2%")
    check(s["cmp"]["verdict"] == "PASS", "hold 分布判定 PASS")
    check(not any("Q7" in w for w in doc["warnings"]), "2.5% 外溢不报 Q7")
    check_near(s["pred"]["q_pred_doc"], abs(1 - 120.0 / (2 * (1000 / 16.9))), 1e-6,
               "q_pred_doc = |1 - R/(k*f)|")

    print("\n=== B: 35 fps / k=4（非整除档，必须报 Q7）===")
    T = 1000.0 / 35.0
    rows_b = [win(t_ms=0.0, win_s=40 * T / 1000.0, k=4, M1_batches=40,
                  M5_hold2=0, M5_hold3=23, M5_hold4=17, M8_alt=23, M8_run=2,
                  I_game_ms=T, I_arrival_ms=T, F_xn=4.0) for _ in range(8)]
    for i, r in enumerate(rows_b):
        r["t_ms"] = 1000.0 * 40 * T / 1000.0 * i
    d = write_case(rows_b)
    doc = run_tool(d)
    s = steady_by_k(doc)[4]
    check_near(s["T_ms"], T, 0.05, "T = 28.57 ms")
    check_near(s["pred"]["s_vb"], 3.4286, 0.002, "s = 3.43 vb（整数格无解）")
    check_near(s["pred"]["hold_hist"][3], 0.5714, 0.005, "预测 3vb = 57.1%")
    check_near(s["pred"]["hold_hist"][4], 0.4286, 0.005, "预测 4vb = 42.9%")
    check(s["cmp"]["verdict"] == "PASS", "实测 57.5/42.5 与模型一致 -> PASS")
    check(any("Q7" in w for w in doc["warnings"]),
          "q_meas=0 但 43% 是 4vb -> 报 Q7（整数间距不等于均匀）")
    check_near(s["pred"]["q_pred_slots"], abs(3.4286 - 3) / 3.4286, 0.002,
               "q_pred_slots = |s - round(s)| / s")

    print("\n=== C: k=3 -> k=4 换档（Q5）===")
    rows_c = []
    for i in range(12):
        k = 3 if i < 6 else 4
        rows_c.append(win(t_ms=676.0 * i, k=k, K_k_switches=0 if i < 6 else 1))
    d = write_case(rows_c)
    doc = run_tool(d)
    ks = sorted(steady_by_k(doc))
    check(ks == [3, 4], "稳态按 k 分组：%s" % ks)
    check(len(doc["switch"]) == 3, "换档窗 3 个被剔除（首窗 + 边界两侧），实得 %d"
          % len(doc["switch"]))
    why = " ".join(x["why"] for x in doc["switch"])
    check("k changed" in why and "k changes next" in why, "换档原因被记录")
    check(steady_by_k(doc)[3]["n_win"] == 4 and steady_by_k(doc)[4]["n_win"] == 5,
          "k=3 剩 4 窗、k=4 剩 5 窗")

    print("\n=== D: 颜色捕获复制（run 不可用）===")
    rows_d = [win(t_ms=676.0 * i, I_dup_ratio=0.9) for i in range(5)]
    d = write_case(rows_d)
    doc = run_tool(d)
    check(any("不可用" in w for w in doc["warnings"]), "dup=0.9 -> run 不可用告警")

    print("\n=== E: 坏行 + gap 账本 + per1k 加权 ===")
    rows_e = [win(t_ms=676.0 * i, P4_gap_per1k=2.0, P4_outputs=80) for i in range(5)]
    d = write_case(rows_e, bad_lines=2)
    doc = run_tool(d)
    check(doc["bad_lines"] == 2, "坏行计数 = 2")
    s = steady_by_k(doc)[2]
    check_near(s["ledger_per1k"]["gap"], 2.0, 1e-6, "per1k 按输出张数加权 = 2.0")
    check(any("gap=" in w for w in doc["warnings"]), "gap >= 1/1k 告警")

    print("\n=== F: 30 fps / k=4（整数格 + 输入抖动 -> JITTER，不是 FAIL）===")
    rows_f = [win(k=4, win_s=40 * (1000.0 / 30.0) / 1000.0, M1_batches=40,
                  M5_hold2=0, M5_hold3=3, M5_hold4=34, M5_hold5p=3,
                  M8_alt=6, M8_run=20, I_game_ms=1000.0 / 30.0, F_xn=4.0)
              for _ in range(6)]
    for i, r in enumerate(rows_f):
        r["t_ms"] = 1333.3 * i
    d = write_case(rows_f)
    doc = run_tool(d)
    s = steady_by_k(doc)[4]
    check_near(s["pred"]["s_vb"], 4.0, 0.001, "s = 4.00 vb（整数格）")
    check(s["pred"]["q_pred_slots"] <= 0.01, "模型只预测单桶（q_pred_slots ≤1%）")
    check(s["cmp"]["verdict"] == "JITTER", "7.3/7.5 外溢 -> JITTER（不是 FAIL）")
    check(any("JITTER" in w or "外溢" in w for w in doc["warnings"]), "外溢被报为 Q3/Q9")

    print("\n=== G: s 偏离整数 0.3%（4.011）时也应判 JITTER，不是 FAIL ===")
    rows_g = []
    for i in range(6):
        T = 33.42
        rows_g.append(win(k=4, win_s=40 * T / 1000.0, M1_batches=40,
                          M5_hold2=0, M5_hold3=3, M5_hold4=34, M5_hold5p=3,
                          M8_alt=6, M8_run=20, I_game_ms=T, F_xn=4.0))
    for i, r in enumerate(rows_g):
        r["t_ms"] = 1336.8 * i
    d = write_case(rows_g)
    doc = run_tool(d)
    s = steady_by_k(doc)[4]
    check_near(s["pred"]["s_vb"], 4.0104, 0.002, "s = 4.010 vb（非精确整数）")
    check(s["pred"]["q_pred_slots"] <= 0.01, "q_pred_slots = 0.26%% ≤1%%")
    check(s["cmp"]["verdict"] == "JITTER", "0.26%% 偏离仍判 JITTER（不是 FAIL）")

    print("\n=== H: 主导桶不一致时必须判 FAIL（模型/口径错）===")
    # T=1000/35 -> s=3.43（模型主导桶 3vb），但实测全在 4vb。
    rows_h = [win(k=4, win_s=40 * (1000.0 / 35.0) / 1000.0, M1_batches=40,
                  M5_hold2=0, M5_hold3=0, M5_hold4=40, M5_hold5p=0,
                  M8_alt=0, I_game_ms=1000.0 / 35.0, F_xn=4.0) for _ in range(6)]
    for i, r in enumerate(rows_h):
        r["t_ms"] = 1142.8 * i
    d = write_case(rows_h)
    doc = run_tool(d)
    s = steady_by_k(doc)[4]
    check(s["cmp"]["dom_pred"] == 3 and s["cmp"]["dom_meas"] == 4,
          "模型说 3vb、实测 4vb")
    check(s["cmp"]["verdict"] == "FAIL", "主导桶不一致 -> FAIL")
    check(any("主导桶不一致" in w for w in doc["warnings"]), "告警报的是口径问题")

    print("\n=== I: R 组（渲染卡侧）字段 ===")
    rows_i = []
    for i in range(5):
        r = win(t_ms=676.0 * i, k=3, M5_hold2=0, M5_hold3=40, M5_hold4=0,
                R12_rs_samples=4, R1_gpu_3d_p25=0.96, R1_gpu_3d_p50=0.97,
                R1_gpu_3d_max=0.99, R2_gpu_copy_max=0.02,
                R6_c_in_ms=24.1, R7_f_cap_hz=41.5,
                R3_vram_used_mb=9200, R4_vram_budget_mb=12242, R5_vram_nonlocal_mb=12,
                R8_clock_mhz=1890, R9_temp_c=64, R10_power_w=220, R11_cpu_bound=0)
        rows_i.append(r)
    d = write_case(rows_i)
    doc = run_tool(d)
    s = steady_by_k(doc)[3]
    check_near(s["L_p25"], 0.96, 1e-6, "L_p25 透传到聚合结果")
    check_near(s["c_in_ms"], 24.1, 1e-6, "c_in_ms 透传")
    check_near(s["f_cap_hz"], 41.5, 1e-6, "f_cap_hz 透传")
    check_near(s["vram_used_mb"], 9200, 1e-6, "VRAM used 透传")
    check(s["rs_samples"] == 16, "rs_samples 求和 = 4×4 窗")
    check(s["cpu_bound_wins"] == 0, "R11=0 时 cpu_bound_wins = 0")
    # 文本报告要出现 render side 段
    p = subprocess.run([sys.executable, TOOL, d], capture_output=True, text=True)
    check("render side" in p.stdout, "文本报告里出现 render side 段")
    check("24.10" in p.stdout and "41.5" in p.stdout, "报告打印 c_in 与 f_cap")

    print("\n=== J: 节拍 beat = |C/k − f|（DESIGN_CLEAN_SLATE §2.8）===")
    rows_j = [win(t_ms=676.0 * i, k=2, refresh_hz=120, I_game_ms=16.67,
                  K_probe_free_hz=57.0) for i in range(4)]
    d = write_case(rows_j)
    doc = run_tool(d)
    s = steady_by_k(doc)[2]
    check_near(s["beat_free_hz"], 3.0, 0.02, "f_free=57, k=2 → beat_free = 3.0 Hz")
    check_near(s["beat_meas_hz"], 0.01, 0.02, "f_meas=60 → beat_meas ≈ 0（credit 钉住）")
    check_near(s["probe_free_hz"], 57.0, 1e-6, "probe_free 透传")

    print("\n=== K: 2026-11-28 新增的采集点（T3 / G1 / F6 / M10 / V4 / 决策轨迹）===")
    rows_k = [win(t_ms=333.0 * i, k=3, refresh_hz=120, I_game_ms=25.0, R6_c_in_ms=9.0,
                  T3_pub_to_present_p50_us=42000.0, T3_pub_to_present_p95_us=48000.0,
                  K_bp_wait_us=12000, K_f_cap_hz=50.2, K_f_cap_src=1, K_fg_off=0,
                  K_kernel_depth=2, G1_ours_gpu_ms=1.25, G1_ours_gpu_max=2.0,
                  R3_vram_used_mb=6400, R12_rs_samples=4, R1_gpu_3d_p25=0.44,
                  F6_status_ok=1, F6_frames_presented=3, M10_presentcount_delta=1,
                  M10_refreshcount_delta=3, V4_mv_samples=100, V4_mv_mag=0.032)
              for i in range(8)]
    d = write_case(rows_k)
    # 决策轨迹：每 2 s 一条，第 4 条换档 3 -> 2
    with open(os.path.join(d, "events.jsonl"), "w", encoding="utf-8") as f:
        for i in range(6):
            f.write(json.dumps({"t_ms": 2000.0 * i, "kind": "decision", "sev": "info",
                                "src": "probe", "f_cap": 50.2, "k": 3 if i < 4 else 2,
                                "pending": 2, "wait_share": 0.47, "kernel_depth": 2,
                                "fg_off": 0}) + "\n")
    doc = run_tool(d)
    s = steady_by_k(doc)[3]
    check_near(s["t3_p50_us"], 42000.0, 1e-6, "T3 p50 透传")
    check_near(s["bp_wait_us"], 12000.0, 1e-6, "K_bp_wait_us 透传")
    check(s["wait_share"] is not None and s["wait_share"] > 0.3,
          "waitShare = bp_wait/T 算出来了（%.2f）" % (s["wait_share"] or 0))
    check_near(s["gpu_ours_ms"], 1.25, 1e-6, "G1 我们的 GPU 时间透传")
    check_near(s["mv_mag"], 0.032, 1e-6, "V4 运动能量透传")
    check(s["f6_ok"] >= 6 and s["f6_frames"] >= 18, "F6 状态计数与 framesPresented 求和")
    check(s["pc_delta"] >= 6 and s["rc_delta"] >= 18, "M10 PresentCount / SyncRefreshCount 求和")
    p = subprocess.run([sys.executable, TOOL, d], capture_output=True, text=True)
    check("latency & control" in p.stdout, "文本报告出现 latency & control 段")
    check("present status" in p.stdout, "文本报告出现 present status 段")
    check("decision trace" in p.stdout, "文本报告出现 decision trace 段")
    check("3->2" in p.stdout or "3 ->2" in p.stdout or "3.1s" in p.stdout or "->2" in p.stdout,
          "决策轨迹里能看到换档")

    print("\n%d checks, %d failure(s)" % (checks, fails))
    return 0 if fails == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
