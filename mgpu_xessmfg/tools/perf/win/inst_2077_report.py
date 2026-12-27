#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""CP2077 / PBZ / Khazan real-machine instrumentation preflight + summary.

    preflight <run_dir> [--base DIR] [--game-dir DIR] [--game-exe EXE]
    summary   <run_dir> [--base DIR] [--game-dir DIR] [--game-exe EXE]
                        [--cons-log NAME]

preflight compares deployed files with build outputs (producer DLL, vrr_host,
fr_*.cso shaders); for PBZ (--game-exe PBZ.exe) it also compares the three
fakerFG shim copies (dxgi.dll / nvngx_dlssg.dll / fakerFG.dll) against
build\\Release\\fakerFG.dll.  exit 2 on mismatch.
summary parses prod/xess_mfg_producer.log + cons/<cons-log>
(default game2077_consumer.log; PBZ: gamepbz_consumer.log)
([split] wall/sum/bytes, [gpu] join col_tail/col_skew, pub_age, ...) and writes
<run_dir>/summary.txt.
"""
import argparse
import hashlib
import os
import re
import sys

DEFAULT_BASE = r"E:\mgpu_trackb_test"
DEFAULT_GAME = r"E:\SteamLibrary\steamapps\common\Cyberpunk 2077\bin\x64"


def md5_file(path):
    try:
        h = hashlib.md5()
        with open(path, "rb") as f:
            for chunk in iter(lambda: f.read(1 << 20), b""):
                h.update(chunk)
        return h.hexdigest()
    except OSError:
        return None


def find_base(arg):
    base = arg or os.environ.get("MGPU_TEST_ROOT") or os.path.dirname(os.path.abspath(__file__))
    if not os.path.isdir(os.path.join(base, "build")):
        base = DEFAULT_BASE
    return base


def cmd_preflight(args):
    base = find_base(args.base)
    game = args.game_dir or os.environ.get("MGPU_GAME_DIR") or DEFAULT_GAME
    lines = []

    def emit(s):
        lines.append(s)
        print(s)

    emit("preflight base=%s" % base)
    emit("preflight game=%s" % game)
    ok_all = True

    def cmp_one(label, exp_abs, act_abs, needed=True):
        nonlocal ok_all
        he, ha = md5_file(exp_abs), md5_file(act_abs)
        if he is None:
            st = "MISSING_EXPECTED"
        elif ha is None:
            st = "MISSING_DEPLOYED"
        elif he == ha:
            st = "OK"
        else:
            st = "MISMATCH"
        if st != "OK" and needed:
            ok_all = False
        emit("[%s] %-34s exp=%s act=%s %s" % (
            st, label, os.path.basename(exp_abs), os.path.basename(act_abs),
            ("md5=" + ha[:12]) if ha else ""))
        return st == "OK"

    prod_exp = os.path.join(base, "build", "Release", "xess_mfg_producer.dll")
    cmp_one("producer.dll -> game dir", prod_exp, os.path.join(game, "xess_mfg_producer.dll"), True)
    cmp_one("producer.dll -> bin", prod_exp, os.path.join(base, "bin", "xess_mfg_producer.dll"), False)
    vrr_exp = os.path.join(base, "build", "Release", "mgpu_vrr_host.exe")
    cmp_one("vrr_host.exe -> bin", vrr_exp, os.path.join(base, "bin", "mgpu_vrr_host.exe"), True)

    exp_dir = os.path.join(base, "bin", "shaders")
    game_shaders = os.path.join(game, "shaders")
    cso_names = sorted(f for f in os.listdir(exp_dir)
                       if f.startswith("fr_") and f.endswith(".cso")) \
        if os.path.isdir(exp_dir) else []
    if not cso_names:
        ok_all = False
        emit("[MISMATCH] no fr_*.cso under %s" % exp_dir)
    n_bad = 0
    for name in cso_names:
        if not cmp_one("cso " + name, os.path.join(exp_dir, name),
                       os.path.join(game_shaders, name), True):
            n_bad += 1
    emit("preflight cso checked=%d bad=%d" % (len(cso_names), n_bad))

    exe = os.path.join(game, args.game_exe)
    emit("[%s] game exe %s" % ("OK" if os.path.isfile(exe) else "MISSING", exe))
    cfg = os.path.join(game, "fr_codec.cfg")
    try:
        txt = open(cfg, "r", errors="replace").read().strip()
        if txt[:1] == "1":
            emit("[OK] fr_codec.cfg=%r" % txt)
        else:
            emit("[WARN] fr_codec.cfg=%r (recommend '1' for MV+DP FR; env MGPU_FR_CODEC overrides)" % txt)
    except OSError:
        emit("[WARN] fr_codec.cfg not found: %s" % cfg)
    # ★ 2026-12-25（Wuchang 真机 consumer 起不来根因）：fr_ready() 要求 exe 同目录存在
    #   非空 fr_codec.hlsl（哪怕用构建期 CSO，缺它也会 "codec disabled" → 每帧 fail_enc →
    #   pub=0 → consumer stream starve）。preflight 必须检查，不能再靠游戏日志才发现。
    hlsl_game = os.path.join(game, "fr_codec.hlsl")
    hlsl_src = None
    for cand in (os.path.join(base, "bench", "fr_codec.hlsl"),
                 os.path.join(base, "src", "tools", "perf", "win", "fr_codec.hlsl"),
                 os.path.join(base, "tools", "perf", "win", "fr_codec.hlsl")):
        if os.path.isfile(cand):
            hlsl_src = cand
            break
    if (not os.path.isfile(hlsl_game)) or os.path.getsize(hlsl_game) == 0:
        ok_all = False
        emit("[MISSING_DEPLOYED] fr_codec.hlsl -> game dir  exp=%s act=%s (codec would be disabled!)"
             % (os.path.basename(hlsl_src) if hlsl_src else "fr_codec.hlsl", hlsl_game))
    else:
        hg = md5_file(hlsl_game)
        hs = md5_file(hlsl_src) if hlsl_src else None
        if hs is not None and hg != hs:
            emit("[WARN] fr_codec.hlsl differs from source  deployed=%s src=%s (update deploy)"
                 % (hg[:12] if hg else "?", hs[:12]))
        else:
            emit("[OK] fr_codec.hlsl -> game dir  md5=%s" % (hg[:12] if hg else "?"))
    # 2026-12-27: check fakerFG aliases for every game (CP2077/PBZ:dxgi/nvngx_dlssg/fakerFG;
    # Wuchang keeps real plugin -> dxgi/fakerFG only, nvngx_dlssg must be absent).
    fk_exp = os.path.join(base, "build", "Release", "fakerFG.dll")
    ge = args.game_exe.lower()
    names = ("dxgi.dll", "fakerFG.dll") if "project_plague" in ge else ("dxgi.dll", "nvngx_dlssg.dll", "fakerFG.dll")
    for n in names:
        cmp_one("fakerFG.dll -> " + n, fk_exp, os.path.join(game, n), True)
    if "project_plague" in ge:
        psh = os.path.join(game, "nvngx_dlssg.dll")
        if os.path.isfile(psh):
            emit("[WARN] nvngx_dlssg.dll present in Wuchang dir (should be removed; plugin must use driver NGX)")
    for n in ("dxgi.dll", "fakerFG.dll", "nvngx_dlssg.dll"):
        p = os.path.join(game, n)
        emit("[%s] %s" % ("OK" if os.path.isfile(p) else "WARN", n))

    try:
        os.makedirs(args.run_dir, exist_ok=True)
        with open(os.path.join(args.run_dir, "preflight.txt"), "w", encoding="utf-8") as f:
            f.write("\n".join(lines) + "\n")
    except OSError as e:
        emit("preflight write failed: %s" % e)
    emit("preflight RESULT: %s" % ("OK" if ok_all else "FAIL"))
    return 0 if ok_all else 2


def parse_lines(path):
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            return f.readlines()
    except OSError:
        return None


def stats(vals):
    if not vals:
        return None
    return {"n": len(vals), "mean": sum(vals) / len(vals),
            "min": min(vals), "max": max(vals), "last": vals[-1]}


def fmt_stats(name, st, unit="ms", nd=2):
    if not st:
        return "%s: (no samples)" % name
    f = "%." + str(nd) + "f"
    return ("%s: n=%d mean=" + f + " min=" + f + " max=" + f + " last=" + f +
            " %s") % (name, st["n"], st["mean"], st["min"], st["max"],
                      st["last"], unit)


def cmd_summary(args):
    base = find_base(args.base)
    run = args.run_dir
    prod_log = os.path.join(run, "prod", "xess_mfg_producer.log")
    cons_log = os.path.join(run, "cons", args.cons_log)
    out_lines = []

    def emit(s):
        out_lines.append(s)
        print(s)

    ge = args.game_exe.lower()
    title = "PBZ" if ge == "pbz.exe" else (
        "PRAGMATA" if "pragmata" in ge else (
        "KHAZAN" if ("bbq" in ge or "khazan" in ge) else (
            "WUCHANG" if "project_plague" in ge else "CP2077")))
    emit("=== %s instrumentation summary ===" % title)
    emit("run_dir=%s" % run)

    # ---------------- producer ----------------
    pl = parse_lines(prod_log)
    if pl is None:
        emit("[WARN] producer log missing: %s" % prod_log)
    else:
        emit("--- producer: %s (%d lines) ---" % (prod_log, len(pl)))
        re_pso = re.compile(r"\[fr\] pso (fr_\w+) <- build-time CSO \((\d+) bytes\)")
        pso = {}
        for ln in pl:
            m = re_pso.search(ln)
            if m:
                pso[m.group(1)] = int(m.group(2))
        exp_dir = os.path.join(base, "bin", "shaders")
        cso_bad = []
        for name, sz in sorted(pso.items()):
            try:
                esz = os.path.getsize(os.path.join(exp_dir, name + ".cso"))
            except OSError:
                esz = -1
            tag = "new" if (esz == sz and esz > 0) else "OLD/MISMATCH(exp=%d)" % esz
            emit("CSO %-16s log=%d %s" % (name, sz, tag))
            if esz != sz:
                cso_bad.append(name)
        if cso_bad:
            emit("[WARN] producer loaded non-new CSO: %s" % ",".join(cso_bad))

        re_split = re.compile(
            r"\[split\]\s+enc\s+mv=([0-9.]+)\s+dp=([0-9.]+)\s+col=([0-9.]+)\s+ms")
        re_split_full = re.compile(
            r"\[split\]\s+enc\s+mv=([0-9.]+)\s+dp=([0-9.]+)\s+col=([0-9.]+)\s+ms"
            r"[^\r\n]*?wall=(-?[0-9.]+)\s+sum=([0-9.]+)"
            r"[^\r\n]*?bytes\(mv=([0-9.]+)\s+dp=([0-9.]+)\s+col=([0-9.]+)\s+MB\)")
        mv, dp, col, wall, sm = [], [], [], [], []
        bmv, bdp, bcol = [], [], []
        for ln in pl:
            m = re_split_full.search(ln)
            if m:
                mv.append(float(m.group(1)))
                dp.append(float(m.group(2)))
                col.append(float(m.group(3)))
                w = float(m.group(4))
                if w >= 0.0:
                    wall.append(w)
                sm.append(float(m.group(5)))
                bmv.append(float(m.group(6)))
                bdp.append(float(m.group(7)))
                bcol.append(float(m.group(8)))
                continue
            m = re_split.search(ln)
            if m:
                mv.append(float(m.group(1)))
                dp.append(float(m.group(2)))
                col.append(float(m.group(3)))
        if not mv:
            emit("split: (no samples; old DLL or split path off)")
        else:
            emit(fmt_stats("enc mv", stats(mv)))
            emit(fmt_stats("enc dp", stats(dp)))
            emit(fmt_stats("enc col", stats(col)))
            emit(fmt_stats("enc wall", stats(wall)))
            emit(fmt_stats("enc sum", stats(sm)))
            if wall and sm:
                r = [w / s for w, s in zip(wall, sm) if s > 0]
                emit(fmt_stats("wall/sum ratio", stats(r), unit="", nd=2))
            nzb = [i for i, v in enumerate(bmv) if v > 0.0]
            if nzb:
                emit("bytes MB: mv=%.2f dp=%.2f col=%.2f (mean over %d nonzero samples)" % (
                    sum(bmv[i] for i in nzb) / len(nzb),
                    sum(bdp[i] for i in nzb) / len(nzb),
                    sum(bcol[i] for i in nzb) / len(nzb), len(nzb)))
        re_coded = re.compile(
            r"\[fr\] coded\s+(mv|depth|colour|ui)\s+([0-9.]+) MB/frame[^\r\n]*?([0-9.]+)x")
        coded = {}
        for ln in pl:
            m = re_coded.search(ln)
            if m:
                coded[m.group(1)] = (float(m.group(2)), float(m.group(3)))
        if coded:
            emit("coded log last: " + " ".join(
                "%s=%.2fMB(%.2fx)" % (k, v[0], v[1]) for k, v in sorted(coded.items())))
        # ---- limiter + cap (k3/c3 experiments) ----
        re_lim = re.compile(
            r"lim\(calls=(\d+) engage=(\d+) waits=(\d+) wait_sum=(\d+) wait_max=(\d+) lk=(\d+)\)")
        re_cap = re.compile(
            r"cap: work_p50=(\d+) us work_p95=(\d+) us wait_p50=(\d+) us n=(\d+)")
        lim_avg, lim_max, last_lk, last_cap = [], 0, 0, None
        for ln in pl:
            m = re_lim.search(ln)
            if m and int(m.group(1)) > 0:
                waits = int(m.group(3)); wsum = int(m.group(4))
                if waits > 0:
                    lim_avg.append((wsum / float(waits)) / 1000.0)   # ms per wait
                lim_max = max(lim_max, int(m.group(5)))
                last_lk = int(m.group(6))
            m = re_cap.search(ln)
            if m:
                last_cap = tuple(int(x) for x in m.groups())
        if lim_avg:
            emit("lim: lk=%d wait_avg=%.2fms wait_avg_max=%.2fms wait_max=%dus (n=%d intervals)" % (
                last_lk, sum(lim_avg) / len(lim_avg), max(lim_avg), lim_max, len(lim_avg)))
        else:
            emit("lim: lk=%d (no engaged intervals)" % last_lk)
        if last_cap:
            emit("cap last: work_p50=%dus work_p95=%dus wait_p50=%dus n=%d" % last_cap)

    # ---------------- consumer ----------------
    cl = parse_lines(cons_log)
    if cl is None:
        emit("[WARN] consumer log missing: %s" % cons_log)
    else:
        emit("--- consumer: %s (%d lines) ---" % (cons_log, len(cl)))
        vals = {k: [] for k in (
            "col_dec", "prep_conv", "prep_dec", "prep_hud",
            "pres_copy", "pres_exec", "col_tail", "col_skew", "pub_age")}
        last_host = None
        last_pf = None
        last_lat = None
        exit_code = None
        dev_removed = 0
        p_col = re.compile(r"\[gpu\] col dec=([0-9.]+) ms")
        p_prep = re.compile(r"\[gpu\] prep conv=([0-9.]+) dec\+up2=([0-9.]+) hud=([0-9.]+) ms")
        p_pres = re.compile(r"\[gpu\] pres copy\+tag=([0-9.]+) exec=([0-9.]+) ms")
        p_join = re.compile(r"\[gpu\] join col_tail=(-?[0-9.]+) col_skew=(-?[0-9.]+) ms")
        p_pub = re.compile(r"\[colour\] stream\(C\):.*?pub_age_ms=([0-9.]+) pub_age_max=([0-9.]+)")
        p_pf = re.compile(r"\[gpu\] pf call=(\d+) made=(\d+) hit=(\d+) miss=(\d+) "
                          r"invalid=(\d+) nonew=(\d+) fwait=(\d+) busy=(\d+)")
        p_lat = re.compile(
            r"\[lat\] wgc_arr=([0-9.]+)ms\(max ([0-9]+) n=(\d+)\) \| "
            r"wgc_cap=([0-9.]+)ms\(max ([0-9]+) n=(\d+)\) \| "
            r"real_at_present=([0-9.]+)ms\(max ([0-9]+) n=(\d+)\)")
        p_host = re.compile(
            r"\[host\] .*?in=([0-9.]+) psup=([0-9.]+) out_decl=([0-9.]+) "
            r"out_meas=([0-9.]+) flip=([0-9.]+)Hz rpp=([0-9.]+) "
            r"present=([0-9.]+)/([0-9.]+)/([0-9.]+)ms")
        p_exit = re.compile(r"^exit=(\d+)")
        for ln in cl:
            m = p_col.search(ln)
            if m:
                vals["col_dec"].append(float(m.group(1)))
            m = p_prep.search(ln)
            if m:
                vals["prep_conv"].append(float(m.group(1)))
                vals["prep_dec"].append(float(m.group(2)))
                vals["prep_hud"].append(float(m.group(3)))
            m = p_pres.search(ln)
            if m:
                vals["pres_copy"].append(float(m.group(1)))
                vals["pres_exec"].append(float(m.group(2)))
            m = p_join.search(ln)
            if m:
                vals["col_tail"].append(float(m.group(1)))
                vals["col_skew"].append(float(m.group(2)))
            m = p_pub.search(ln)
            if m:
                vals["pub_age"].append(float(m.group(1)))
            m = p_pf.search(ln)
            if m:
                last_pf = tuple(int(x) for x in m.groups())
            m = p_lat.search(ln)
            if m:
                last_lat = tuple(float(x) for x in m.groups())
            m = p_host.search(ln)
            if m:
                last_host = m.groups()
            m = p_exit.search(ln.strip())
            if m:
                exit_code = int(m.group(1))
            if "DEVICE REMOVED" in ln or "DEVICE_HUNG" in ln:
                dev_removed += 1
        emit(fmt_stats("col dec", stats(vals["col_dec"])))
        emit(fmt_stats("prep conv", stats(vals["prep_conv"])))
        emit(fmt_stats("prep dec+up2", stats(vals["prep_dec"])))
        emit(fmt_stats("prep hud", stats(vals["prep_hud"])))
        emit(fmt_stats("join col_tail", stats(vals["col_tail"])))
        emit(fmt_stats("join col_skew", stats(vals["col_skew"])))
        emit(fmt_stats("pub_age", stats(vals["pub_age"])))
        emit(fmt_stats("pres copy", stats(vals["pres_copy"])))
        emit(fmt_stats("pres exec", stats(vals["pres_exec"])))
        if last_pf:
            emit("pf last: call=%d made=%d hit=%d miss=%d invalid=%d nonew=%d fwait=%d busy=%d"
                 % last_pf)
        else:
            emit("pf last: (none)")
        if last_lat:
            emit("lat last: wgc_arr=%.1f wgc_cap=%.1f(max %.0f) real_at_present=%.1f(max %.0f)"
                 % (last_lat[0], last_lat[3], last_lat[4], last_lat[6], last_lat[7]))
        if last_host:
            (hin, psup, out_decl, out_meas, flip, rpp, p50, p95, pmax) = last_host
            emit("host last: in=%s psup=%s out_decl=%s out_meas=%s flip=%sHz rpp=%s "
                 "present=%s/%s/%s ms" % (hin, psup, out_decl, out_meas, flip, rpp, p50, p95, pmax))
        else:
            emit("host: (no [host] rate line)")
        # ---- k diagnostics (k3/c3 experiments) ----
        re_fgk = re.compile(r"\[host\] fg: k=(\d+) auto=(\d)")
        re_loopk = re.compile(r"\[host\] loop:.*?\|\s*k=(\d+)\s")
        re_ratek = re.compile(r"\[host\] rate=.*?k=(\d+)")
        re_kchg = re.compile(
            r"\[host\] (k probe:.*|measure->k:.*|k sel:.*|fsr:.*|band:.*|k_ceil.*)")
        re_ck = re.compile(r"k_apply.*?from=(\d+) to=(\d+)")
        fg_auto, last_loop_k, last_rate_k = None, None, None
        kchg = []
        for ln in cl:
            m = re_fgk.search(ln)
            if m:
                fg_auto = (int(m.group(1)), int(m.group(2)))
            m = re_loopk.search(ln)
            if m:
                last_loop_k = int(m.group(1))
            m = re_ratek.search(ln)
            if m:
                last_rate_k = int(m.group(1))
            m = re_kchg.search(ln)
            if m:
                kchg.append(m.group(1).strip()[:120])
        if fg_auto is not None:
            emit("fg init: k=%d auto=%d" % fg_auto)
        emit("k last: loop_k=%s rate_k=%s k_change_lines=%d" % (
            str(last_loop_k), str(last_rate_k), len(kchg)))
        for kc in kchg[-6:]:
            emit("  kchg: " + kc)
        emit("exit=%s DEVICE_REMOVED_lines=%d" % (str(exit_code), dev_removed))

        # ---------------- bus mode (MGPU_FG_BUS=1, 2026-12-27) ----------------
        bus_mode_lines = [l for l in cl if "[supervisor] bus mode" in l]
        if bus_mode_lines:
            emit("--- bus mode (MGPU_FG_BUS=1) ---")
            emit("  " + bus_mode_lines[0].strip()[:170])
            for l in cl:
                if l.startswith("[supervisor] bus ") and "mode" not in l:
                    emit("  " + l.strip()[:200])
            def _cnt(sub):
                return sum(1 for l in cl if sub in l)
            emit("  sup: spawn=%d standby_spawn=%d reuse=%d active=%d present_ready=%d wexit=%d "
                 "hot_ready=%d warm_armed=%d plan_applied=%d worker_ready=%d "
                 "ev_active=%d ev_reset_layout=%d starve=%d" % (
                     _cnt("[sup] spawn sid="), _cnt("[sup] standby spawn"),
                     _cnt("[sup] standby reuse"), _cnt("[sup] ACTIVE sid="),
                     _cnt("[sup] present ready"), _cnt("[sup] worker exit"),
                     _cnt("[sup] hot standby ready"), _cnt("[sup] warm standby armed"),
                     _cnt("[sup] plan applied"), _cnt("[sup] worker ready"),
                     _cnt("[host] bus: EvSessionActive"), _cnt("[host] bus: EvResetLayout"),
                     _cnt("stream starve")))
            fg_lines = parse_lines(os.path.join(run, "prod", "fakerFG.log")) or []
            for l in fg_lines:
                if "fg_governor: bus" in l:
                    emit("  prod: " + l.strip()[:160])
                    break
            p_ev = sum(1 for l in fg_lines if "[ev] who=P" in l)
            emit("  prod fakerFG.log: lines=%d P_events=%d" % (len(fg_lines), p_ev))
            from collections import deque
            evs = []
            for l in cl + fg_lines:
                m = re.search(r"\[ev\] who=(\w+) event=(\w+) .*?t_us=(\d+)", l)
                if m:
                    evs.append((m.group(1), m.group(2), int(m.group(3))))
            def _lat(a, b):
                dq = deque(); res = []
                for who, evn, t in evs:
                    if (who, evn) == a:
                        dq.append(t)
                    elif (who, evn) == b and dq:
                        res.append((t - dq.popleft()) / 1000.0)
                return res
            for nm, a, b in (
                ("S.req_rx->S.accept_tx", ("S", "req_rx"), ("S", "accept_tx")),
                ("S.accept_tx->P.plan_applied_tx", ("S", "accept_tx"), ("P", "plan_applied_tx")),
                ("P.plan_applied_tx->S.worker_ready_rx", ("P", "plan_applied_tx"), ("S", "worker_ready_rx")),
                ("S.spawn->S.worker_ready_rx", ("S", "spawn"), ("S", "worker_ready_rx")),
                ("S.spawn->S.present_ready_rx", ("S", "spawn"), ("S", "present_ready_rx")),
                ("S.standby_reuse->S.active_tx", ("S", "standby_reuse"), ("S", "active_tx")),
                ("S.standby_reuse->S.present_ready_rx", ("S", "standby_reuse"), ("S", "present_ready_rx")),
                ("S.pause_rx->W.pause_rx", ("S", "pause_rx"), ("W", "pause_rx")),
                ("P.pause_tx->W.pause_rx", ("P", "pause_tx"), ("W", "pause_rx")),
                ("P.resume_tx->W.resume_rx", ("P", "resume_tx"), ("W", "resume_rx")),
                ("S.end_rx->S.end_ack_tx", ("S", "end_rx"), ("S", "end_ack_tx")),
            ):
                r = _lat(a, b)
                if r:
                    rs = sorted(r)
                    emit("  lat %-38s n=%d p50=%.1fms p95=%.1fms max=%.1fms" % (
                        nm, len(rs), rs[len(rs)//2], rs[min(len(rs)-1, int(len(rs)*0.95))], rs[-1]))

    # ---------------- FG data validity / DataHold1X (89 §2 / 90, 2026-12-27) ----------------
    fg_c = [l for l in cl if "[fg-data]" in l]
    fg2 = (parse_lines(os.path.join(run, "prod", "fakerFG.log")) or []) + \
          (parse_lines(os.path.join(run, "prod", "prod_console.log")) or [])
    fg_p = [l for l in fg2 if "[fg-data] P:" in l]
    if fg_c or fg_p:
        emit("--- fg data validity (DataHold1X) ---")
        def _reasons(lines):
            from collections import Counter
            cc = Counter()
            for l in lines:
                m = re.search(r"reason=([a-z_0-9]+)", l)
                if m:
                    cc[m.group(1)] += 1
            return ",".join("%s:%d" % (k, v) for k, v in sorted(cc.items())) or "-"
        holds = [l for l in fg_c if "[fg-data] hold" in l]
        recs = [l for l in fg_c if "[fg-data] recovered" in l]
        cstat = [l for l in fg_c if "[fg-data] C:" in l]
        max_hold_frames = 0
        max_hold_ms = 0
        last_c = ""
        for l in cstat:
            last_c = l
            m = re.search(r"hold_ms_max=(\d+)", l)
            if m:
                max_hold_ms = max(max_hold_ms, int(m.group(1)))
            m = re.search(r"hold_frames=(\d+)", l)
            if m:
                max_hold_frames = max(max_hold_frames, int(m.group(1)))
        for l in recs:
            m = re.search(r"frames=(\d+)", l)
            if m:
                max_hold_frames = max(max_hold_frames, int(m.group(1)))
            m = re.search(r"ms=(\d+)", l)
            if m:
                max_hold_ms = max(max_hold_ms, int(m.group(1)))
        emit("  C: holds=%d recoveries=%d max_hold_frames=%d max_hold_ms=%d reasons=%s" % (
            len(holds), len(recs), max_hold_frames, max_hold_ms, _reasons(holds + recs)))
        if last_c:
            emit("  C last: " + last_c.strip()[:200])
        for l in (holds + recs)[-8:]:
            emit("    " + l.strip()[:190])
        pinv = [l for l in fg_p if "data invalid" in l]
        ptotal = 0
        for l in fg_p:
            m = re.search(r"invalid_total=(\d+)", l)
            if m:
                ptotal = max(ptotal, int(m.group(1)))
        emit("  P: data_invalid_events=%d invalid_total=%d reasons=%s" % (
            len(pinv), ptotal, _reasons(pinv + fg_p)))
    hs = [l for l in cl if "[harness] data-script" in l]
    if hs:
        emit("  harness data-script segments: %d (last: %s)" % (
            len(hs), hs[-1].strip()[:120]))

    # ---------------- perf_stage latest ----------------
    for side, rel in (("P", os.path.join(run, "prod", "perf_stage.csv")),
                      ("C", os.path.join(run, "cons", "perf_stage.csv"))):
        lines = parse_lines(rel)
        if lines is None:
            continue
        last = {}
        for ln in lines:
            parts = ln.strip().split(",")
            if len(parts) >= 4 and parts[1] == side:
                last[parts[2]] = parts[3]
        if last:
            emit("perf_stage %s latest: %s" % (
                side, " ".join("%s=%s" % (k, last[k]) for k in sorted(last))))

    out = os.path.join(run, "summary.txt")
    try:
        with open(out, "w", encoding="utf-8") as f:
            f.write("\n".join(out_lines) + "\n")
        print("summary written: %s" % out)
    except OSError as e:
        print("summary write failed: %s" % e)
    return 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("cmd", choices=("preflight", "summary"))
    ap.add_argument("run_dir")
    ap.add_argument("--base", default=None)
    ap.add_argument("--game-dir", default=None)
    ap.add_argument("--game-exe", default="Cyberpunk2077.exe")
    ap.add_argument("--cons-log", default=None)
    args = ap.parse_args()
    if args.cons_log is None:
        ge = (args.game_exe or "").lower()
        args.cons_log = ("gamepragmata_consumer.log" if "pragmata" in ge
                         else "gamekhazan_consumer.log" if ("bbq" in ge or "khazan" in ge)
                         else "gamepbz_consumer.log" if ge == "pbz.exe"
                         else "game2077_consumer.log")
    if args.cmd == "preflight":
        return cmd_preflight(args)
    return cmd_summary(args)


if __name__ == "__main__":
    sys.exit(main())

