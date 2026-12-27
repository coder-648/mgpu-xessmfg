#!/usr/bin/env python3
# ============================================================================
#  verify_fg_events.py  （docs/rewrite/84 §25.4）
#  事件总线（MGPU_FG_BUS=1）场景自动判定：读 harness_consumer.log 的
#  `[sup]` / `[host] bus:` 行 + pair2 采样，按 tag 判定 PASS/FAIL。
#  用法：python verify_fg_events.py --dir <场景目录> --tag <tag>
# ============================================================================
import argparse
import os
import re
import sys


def read_log(d):
    p = os.path.join(d, "harness_consumer.log")
    if not os.path.isfile(p):
        return []
    with open(p, "r", encoding="utf-8", errors="replace") as f:
        return f.read().splitlines()


def parse(lines, cut_graceful=True):
    info = {
        "bus_mode": False, "sessions": [], "spawns": 0,
        "actives": [], "exit42": 0, "exit_fault": 0, "fault_cnt": 0,
        "pauses": 0, "resumes": 0, "flushes": 0,
        "pair2_min": None, "pair2_n": 0,
        "out_meas": [], "sup_exit": None, "evs": [], "size_mismatch": 0, "mismatch_batches": 0,
        "canvas_rebuilds": 0, "canvas_rebuild_fail": 0,
        "standby_spawn": 0, "standby_reuse": 0,
    }
    for l in lines:
        # 场景收尾：worker 自己优雅退出（exit_code=0）之后的事件不算（那是拆台尾迹）；
        # ev_long_off_teardown 期望会话中途被 EvSessionEnd 回收，不做该截断
        if cut_graceful and "[host] graceful shutdown" in l and "exit_code=0" in l:
            break
        if "[supervisor] bus mode" in l:
            info["bus_mode"] = True
        m = re.search(r"\[sup\] session request sid=(\d+)", l)
        if m:
            info["sessions"].append(int(m.group(1)))
        if re.search(r"\[sup\] spawn sid=\d+ pid=\d+", l):
            info["spawns"] += 1
        m = re.search(r"\[sup\] ACTIVE sid=(\d+) pid=\d+ gen=(\d+)", l)
        if m:
            info["actives"].append((int(m.group(1)), int(m.group(2))))
        m = re.search(r"\[sup\] worker exit sid=\d+ code=(\d+)", l)
        if m:
            c = int(m.group(1))
            if c == 42:
                info["exit42"] += 1
            elif c != 0:
                info["exit_fault"] += 1
        m = re.search(r"\[supervisor\] bus exit accept=\d+ reject=\d+ active=\d+ fault=(\d+)", l)
        if m:
            info["fault_cnt"] = int(m.group(1))
            info["sup_exit"] = l.strip()
        if "[sup] standby spawn" in l:
            info["standby_spawn"] += 1
        if "[sup] standby reuse" in l:
            info["standby_reuse"] += 1
        if "bus: in-proc canvas rebuild" in l and "ok k=" in l:
            info["canvas_rebuilds"] += 1
        if "canvas rebuild" in l and ("FAILED" in l or "abort" in l or "TIMEOUT" in l):
            info["canvas_rebuild_fail"] += 1
        if ("colour/canvas size mismatch" in l) or ("colour copy size mismatch" in l):
            info["size_mismatch"] += 1
            mb = re.search(r"batches=(\d+)", l)
            if mb:
                v = int(mb.group(1))
                if v > info["mismatch_batches"]:
                    info["mismatch_batches"] = v
        if "bus: EvStreamPause" in l:
            info["pauses"] += 1
        elif "bus: EvStreamResume" in l:
            info["resumes"] += 1
        elif "bus: EvFlushHistory" in l:
            info["flushes"] += 1
        m = re.search(r"\[pair2\][^\n]*->\s*([0-9.]+)%", l)
        if m:
            v = float(m.group(1))
            info["pair2_n"] += 1
            info["pair2_min"] = v if info["pair2_min"] is None else min(info["pair2_min"], v)
        m = re.search(r"\[host\] rate=\d+[^\n]*out_meas=([0-9.]+)", l)
        if m:
            info["out_meas"].append(float(m.group(1)))
        m = re.search(r"\[ev\] who=(\w+) event=(\w+)([^\n]*?)t_us=(\d+)", l)
        if m:
            info["evs"].append((m.group(1), m.group(2), int(m.group(4)), m.group(3)))
    info["evs"].sort(key=lambda x: x[2])   # 合并 P 侧日志后按 t_us 排序
    return info


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dir", required=True)
    ap.add_argument("--tag", required=True)
    a = ap.parse_args()
    lines = read_log(a.dir)
    if not lines:
        print("RESULT: FAIL (no harness_consumer.log in %s)" % a.dir)
        return 1
    inf = parse(lines, cut_graceful=(a.tag != "ev_long_off_teardown"))
    # ★ 2026-12-25（84 §27）：P 侧（harness/fakerFG）的 [ev] 行在 prod_console.log 里，单独解析后按 t_us 合并
    pp = os.path.join(a.dir, "prod_console.log")
    if os.path.isfile(pp):
        try:
            with open(pp, "r", encoding="utf-8", errors="replace") as f:
                plines = [l.rstrip("\r\n") for l in f if "[ev] who=P" in l]
            inf["evs"].extend(parse(plines)["evs"])
            inf["evs"].sort(key=lambda x: x[2])
        except OSError:
            pass
    sids = sorted({s for s, _ in inf["actives"]})
    inf["end_rx"] = sum(1 for e in inf["evs"] if e[1] == "end_rx")
    inf["pause_tx"] = sum(1 for e in inf["evs"] if e[1] == "pause_tx")
    gens = [g for _, g in inf["actives"]]
    checks = []

    def ck(name, cond, detail=""):
        checks.append((name, bool(cond), detail))

    ck("bus mode active", inf["bus_mode"], "[supervisor] bus mode")
    # ★ 2026-12-25（85 §10）：颜色帧尺寸与 canvas(sink) 尺寸不一致 -> 1:1 拷贝会留下旧尺寸边带
    #   （"2k 叠在 4k 上"）→ 数据化断言：出现即 FAIL（不依赖人眼）。
    # 噪声口径：canvas 切换后到 worker 重拉完成之间的极少数帧（<=8 批）允许；持续错配 = FAIL
    ck("colour/canvas size mismatch batches <= 8", inf["mismatch_batches"] <= 8,
       "batches=%d lines=%d" % (inf["mismatch_batches"], inf["size_mismatch"]))
    ck("session ACTIVE >= 1", len(inf["actives"]) >= 1,
       "actives=%d gens=%s" % (len(inf["actives"]), gens))
    if a.tag != "ev_long_off_teardown":
        ck("single sid (no session churn)", len(sids) <= 1,
           "sids=%s sessions=%d" % (sids, len(inf["sessions"])))
    if a.tag == "ev_worker_kill":
        ck("worker fault observed (killed)", inf["exit_fault"] >= 1,
           "worker_fault=%d sup_fault=%d" % (inf["exit_fault"], inf["fault_cnt"]))
    else:
        ck("no fault exit", inf["fault_cnt"] == 0 and inf["exit_fault"] == 0,
           "sup_fault=%d worker_fault=%d" % (inf["fault_cnt"], inf["exit_fault"]))
    if inf["pair2_n"] > 0:
        ck("pair2 >= 99.8%", inf["pair2_min"] >= 99.8,
           "min=%.2f%% n=%d" % (inf["pair2_min"], inf["pair2_n"]))
    else:
        ck("pair2 samples", False, "no [pair2] lines")

    tag = a.tag
    if tag == "ev_flap_coalesce":
        ck("flap: zero pause/resume/flush",
           inf["pauses"] == 0 and inf["resumes"] == 0 and inf["flushes"] == 0,
           "pause=%d resume=%d flush=%d" % (inf["pauses"], inf["resumes"], inf["flushes"]))
        ck("flap: single spawn (no session edge)", inf["spawns"] == 1,
           "spawns=%d" % inf["spawns"])
    elif tag == "ev_1x_standby":
        ck("standby: pause/resume >= 1", inf["pauses"] >= 1 and inf["resumes"] >= 1,
           "pause=%d resume=%d flush=%d" % (inf["pauses"], inf["resumes"], inf["flushes"]))
        ck("standby: pause == resume (1 per edge)",
           abs(inf["pauses"] - inf["resumes"]) <= 1,
           "pause=%d resume=%d" % (inf["pauses"], inf["resumes"]))
        ck("standby: no worker respawn", inf["spawns"] == 1 and inf["exit42"] == 0,
           "spawns=%d exit42=%d" % (inf["spawns"], inf["exit42"]))
    elif tag == "ev_geometry":
        ck("geometry: layout reset handled (exit42 respawn or in-proc)",
           inf["exit42"] >= 1 or (gens and max(gens) >= 2),
           "exit42=%d gens=%s" % (inf["exit42"], gens))
        # ★ 2026-12-26（86 §4-1）：canvas 变化（2k↔4k）走 in-proc 重建 —— 不重拉 worker：
        #   （旧版是 canvas 变了就 exit42 同 sid 重拉；现在要求 exit42=0 / spawns=1 / 至少 1 次重建）
        ck("geometry: canvas rebuilt in-proc (no respawn)",
           inf["canvas_rebuilds"] >= 1 and inf["canvas_rebuild_fail"] == 0 and
           inf["exit42"] == 0 and inf["spawns"] == 1,
           "rebuilds=%d fail=%d exit42=%d spawns=%d" % (
               inf["canvas_rebuilds"], inf["canvas_rebuild_fail"],
               inf["exit42"], inf["spawns"]))
        ck("geometry: ACTIVE again (gen advanced)",
           len(inf["actives"]) >= 2 and max(gens) >= 2,
           "actives=%d maxgen=%s" % (len(inf["actives"]), max(gens) if gens else None))
        ck("geometry: same sid across respawn", len(sids) == 1, "sids=%s" % sids)
    elif tag == "ev_worker_kill":
        ck("worker_kill: respawned same sid", inf["spawns"] >= 2 and len(sids) == 1,
           "spawns=%d sids=%s" % (inf["spawns"], sids))
        ck("worker_kill: fault counted", inf["exit_fault"] >= 1 or inf["fault_cnt"] >= 1,
           "worker_fault=%d sup_fault=%d" % (inf["exit_fault"], inf["fault_cnt"]))
        ck("worker_kill: ACTIVE after respawn", len(inf["actives"]) >= 2,
           "actives=%d" % len(inf["actives"]))
    elif tag == "ev_loading_stall":
        ck("stall: session survived (no respawn/exit42)",
           inf["spawns"] == 1 and inf["exit42"] == 0,
           "spawns=%d exit42=%d" % (inf["spawns"], inf["exit42"]))
        ck("stall: still single sid", len(sids) <= 1, "sids=%s" % sids)
    elif tag == "ev_flap_burst":
        ck("flap_burst: zero pause/resume/flush",
           inf["pauses"] == 0 and inf["resumes"] == 0 and inf["flushes"] == 0,
           "pause=%d resume=%d flush=%d" % (inf["pauses"], inf["resumes"], inf["flushes"]))
        ck("flap_burst: single spawn", inf["spawns"] == 1, "spawns=%d" % inf["spawns"])
    elif tag == "ev_menu_burst":
        ck("menu_burst: pause/resume == 2 (1 per off edge)",
           inf["pauses"] == 2 and inf["resumes"] == 2,
           "pause=%d resume=%d" % (inf["pauses"], inf["resumes"]))
        ck("menu_burst: no respawn", inf["spawns"] == 1 and inf["exit42"] == 0,
           "spawns=%d exit42=%d" % (inf["spawns"], inf["exit42"]))
    elif tag == "ev_long_off_teardown":
        ck("teardown: EvSessionEnd observed", inf["end_rx"] >= 1, "end_rx=%d" % inf["end_rx"])
        # ★ 2026-12-26（85 §14 / P3）：长 off 拆会话后 S 会预拉 standby worker；下一次会话直接绑定它
        #   （[sup] standby reuse，同 pid 接管新 sid）→ 不再等 ~1s 冷启动。
        ck("teardown: warm standby reused (fast resume)",
           inf["standby_reuse"] >= 1,
           "standby_spawn=%d reuse=%d" % (inf["standby_spawn"], inf["standby_reuse"]))
        ck("teardown: new session (>=2 sids)", len(sids) >= 2, "sids=%s" % sids)
        ck("teardown: ACTIVE again after off", len(inf["actives"]) >= 2,
           "actives=%d" % len(inf["actives"]))
    elif tag == "ev_consumer_kill":
        ck("consumer_kill: session was ACTIVE", len(inf["actives"]) >= 1,
           "actives=%d" % len(inf["actives"]))

    if inf["out_meas"]:
        om = sorted(inf["out_meas"])
        med = om[len(om) // 2]
        pk = om[-1]
        if tag == "ev_flap_coalesce":
            print("  [info] out_meas median=%.1f peak=%.1f n=%d (ev_flap 不判)" % (med, pk, len(om)))
        elif tag == "ev_geometry":
            # ★ 2026-12-25（85 §10.5）：原来只判「resize 前」峰值（旧路径 canvas 变了就 exit42，
            #   后续窗口无速率）。★ 2026-12-26（86 §4-1）：canvas 走 in-proc 重建、worker 不重启，
            #   消费端全程持续出图 → 收紧为「中位 >= 100Hz」+「峰值 >= 118Hz」。
            ck("out_meas median >= 100Hz", med >= 100.0, "median=%.1f n=%d" % (med, len(om)))
            ck("out_meas peak >= 118Hz", pk >= 118.0, "peak=%.1f n=%d" % (pk, len(om)))
        elif tag in ("ev_1x_standby", "ev_menu_burst", "ev_long_off_teardown"):
            # 这些场景含 1X 段（out≈in）→ 中位会被拉低，改判中位>=80 且峰值>=118（ACTIVE 段达标）
            ck("out_meas median >= 80Hz", med >= 80.0, "median=%.1f n=%d" % (med, len(om)))
            ck("out_meas peak >= 118Hz", pk >= 118.0, "peak=%.1f" % pk)
        else:
            ck("out_meas median >= 100Hz", med >= 100.0, "median=%.1f n=%d" % (med, len(om)))
    else:
        ck("out_meas samples", False, "no rate lines")

    # ---- ★ 2026-12-25（84 §27）：事件响应/处理时延指标（[ev] who/event/t_us，QPC 全机同源） ----
    evs = inf["evs"]
    def pair_lat(a_who, a_ev, b_who, b_ev, same_code=None, b_code=None, max_ms=30000.0,
                 same_gen=False):
        out = []
        for i, (w1, e1, t1, ex1) in enumerate(evs):
            if w1 != a_who or e1 != a_ev:
                continue
            if b_code is not None and ("code=" + str(b_code)) not in ex1:
                continue
            g1 = None
            if same_gen:
                mg = re.search(r"gen=(\d+)", ex1)
                g1 = mg.group(1) if mg else None
            for (w2, e2, t2, ex2) in evs[i + 1:]:
                if w2 == b_who and e2 == b_ev:
                    if same_code is not None and ("code=" + str(same_code)) not in ex2:
                        continue
                    if same_gen:
                        g2 = None
                        mg2 = re.search(r"gen=(\d+)", ex2)
                        g2 = mg2.group(1) if mg2 else None
                        if g1 is None or g2 is None or g1 != g2:
                            continue   # 只配对同一代的 done（exit42 那种没有 done，不能错配到下一代）
                    d = (t2 - t1) / 1000.0
                    if 0.0 <= d < max_ms:
                        out.append(d)
                    break
        return out
    def chain_lat(a_who, a_ev, mid_who, mid_ev, b_who, b_ev, b_code=None):
        """a_tx → (中间的 ready) → b（例如 ready→ACTIVE）"""
        out = []
        for i, (w1, e1, t1, ex1) in enumerate(evs):
            if w1 != a_who or e1 != a_ev:
                continue
            last = None
            for (w2, e2, t2, ex2) in evs[i + 1:]:
                if (w2, e2) in ((mid_who, mid_ev),):
                    last = t2
                if w2 == b_who and e2 == b_ev:
                    if b_code is not None and ("code=" + str(b_code)) not in ex2:
                        continue
                    base = last if last is not None else t1
                    d = (t2 - base) / 1000.0
                    if 0.0 <= d < 30000.0:
                        out.append(d)
                    break
        return out

    def last_req_lat():
        # P 在 S 未启动时会按 accept_timeout 重发 req（排队）→ 只看"最近一次 req_tx"到 S 收到（<200ms）
        out = []
        req_ts = [e[2] for e in evs if e[0] == "P" and e[1] == "req_tx"]
        for e in evs:
            if e[0] != "S" or e[1] != "req_rx":
                continue
            prev = [t for t in req_ts if t <= e[2]]
            if not prev:
                continue
            d = (e[2] - prev[-1]) / 1000.0
            if 0.0 <= d < 200.0:
                out.append(d)
        return out
    METRICS = [
        # (指标名, 采样, 阈值ms p95)
        # P 在 S 未启动时会按 accept_timeout 重发 req（排队）→ 只看"最后一次 req_tx"到 S 收到（<200ms）
        ("P.req->S.req_rx",        last_req_lat(), 20.0),
        ("S.req_rx->S.accept_tx",  pair_lat("S", "req_rx", "S", "accept_tx"), 20.0),
        ("S.accept->P.plan_applied_tx", pair_lat("S", "accept_tx", "P", "plan_applied_tx"), 800.0),
        ("P.plan_applied->S.rx",   pair_lat("P", "plan_applied_tx", "S", "plan_applied_rx"), 20.0),
        ("P.producer_ready->S.rx", pair_lat("P", "producer_ready_tx", "S", "producer_ready_rx"), 20.0),
        ("S.spawn->S.worker_ready", pair_lat("S", "spawn", "S", "worker_ready_rx"), 6000.0),
        ("ready->S.ACTIVE",        chain_lat("P", "producer_ready_tx", "S", "worker_ready_rx", "S", "active_tx"), 80.0),
        ("P.pause->S.pause_rx",    pair_lat("P", "pause_tx", "S", "pause_rx"), 20.0),
        ("S.pause_rx->W.pause_rx", pair_lat("S", "pause_rx", "W", "pause_rx"), 20.0),
        ("P.pause->W.pause (e2e)", pair_lat("P", "pause_tx", "W", "pause_rx"), 30.0),
        ("P.resume->W.resume (e2e)", pair_lat("P", "resume_tx", "W", "resume_rx"), 30.0),
        ("P.geometry->S.geometry_rx", pair_lat("P", "geometry_tx", "S", "geometry_rx"), 20.0),
        ("S.standby_reuse->S.active_tx", pair_lat("S", "standby_reuse", "S", "active_tx"), 300.0),
        # ★ 2026-12-26（85 §15 / P3 增强）：W 真上屏信号 present_ready_rx（首帧 Present / overlay 显示）
        #   冷启动 spawn→present_ready ≈ host init ~1s；warm standby 绑定后应很快上屏。
        ("S.spawn->S.present_ready", pair_lat("S", "spawn", "S", "present_ready_rx"), 6000.0),
        ("S.standby_reuse->S.present_ready", pair_lat("S", "standby_reuse", "S", "present_ready_rx"), 1500.0),
        ("S.reset_layout->W.rx",   pair_lat("S", "reset_layout_tx", "W", "reset_layout_rx"), 30.0),
        # ★ 2026-12-26（86 §4-1）：in-proc 复位现在也包含 canvas 重建（destroy→ResizeBuffers→
        #   create XeFG context，数百 ms）；阈值 800 → 1500ms。纯 history reset（canvas 不变）
        #   仍应 <100ms（看 p50）。
        ("S.reset_layout->W.done (in-proc)", pair_lat("S", "reset_layout_tx", "W", "reset_layout_done", same_gen=True), 1500.0),
        ("S.worker_exit(42)->S.ACTIVE", pair_lat("S", "worker_exit", "S", "active_tx", same_code=42), 3500.0),
        ("S.worker_exit(fault)->S.ACTIVE", pair_lat("S", "worker_exit", "S", "active_tx", same_code=1), 3500.0),
        ("P.end_tx->S.end_rx",     pair_lat("P", "end_tx", "S", "end_rx"), 20.0),
        ("S.end_rx->S.end_ack_tx", pair_lat("S", "end_rx", "S", "end_ack_tx"), 2500.0),
    ]
    print("== fg events latency metrics (ms) ==")
    for name, vals, thr in METRICS:
        if not vals:
            continue
        sv = sorted(vals)
        p50 = sv[len(sv) // 2]
        p95 = sv[min(len(sv) - 1, int(0.95 * (len(sv) - 1)))]
        mx = sv[-1]
        cond = p95 <= thr
        checks.append(("lat " + name, cond, "n=%d p50=%.1f p95=%.1f max=%.1f thr(p95)<=%.0f" % (
            len(sv), p50, p95, mx, thr)))
        print("  [%s] %-30s n=%d p50=%.1f p95=%.1f max=%.1f (thr p95<=%.0f)" % (
            "PASS" if cond else "FAIL", name, len(sv), p50, p95, mx, thr))

    ok = all(c[1] for c in checks)
    print("== fg events verdict tag=%s ==" % tag)
    for name, cond, detail in checks:
        print("  [%s] %-44s %s" % ("PASS" if cond else "FAIL", name, detail))
    print("  summary: sessions=%d spawns=%d active=%d gens=%s exit42=%d pause=%d resume=%d flush=%d pair2_min=%s"
          % (len(inf["sessions"]), inf["spawns"], len(inf["actives"]), gens,
             inf["exit42"], inf["pauses"], inf["resumes"], inf["flushes"], inf["pair2_min"]))
    if inf["sup_exit"]:
        print("  sup: %s" % inf["sup_exit"])
    print("RESULT: %s" % ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
