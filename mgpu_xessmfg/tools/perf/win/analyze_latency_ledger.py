#!/usr/bin/env python3
# -*- coding: utf-8 -*-
# ============================================================================
#  analyze_latency_ledger.py — 2026-12-22 延迟指标补充（输入→屏幕 ledger）
#
#  用法: python analyze_latency_ledger.py <log_dir>
#     log_dir 里可选文件: reflex_sleep.csv, present_trace.csv, wgc_trace.csv,
#                        pacing_trace.csv, flip_trace.csv
#
#  输出:
#   1) driver GetLatency 时间线（ms，p50/p90）：
#      inputSample→simStart（输入采样/等待）、simStart→simEnd、simEnd→submitStart、
#      submitStart→submitEnd、submitEnd→presentStart、presentStart→presentEnd、
#      presentEnd→driverStart、driverStart→driverEnd、driverEnd→osqStart、
#      osqStart→osqEnd、gpuStart→gpuEnd、presentEnd→gpuEnd、inputSample→gpuEnd、
#      inputSample→osqEnd；gpuActive/gpuFrame/crossAdapter/ai 字段。
#   2) TRIGGER_FLASH（游戏输入事件 marker）→ SIMULATION_START / PRESENT_END / GPU_END。
#   3) 消费端：WGC tag→sysrel / sysrel→pickup，cap_fid 配对 pickup→real present。
#
#  时钟：GetLatency 的 frameReport 时间戳单位 µs（NVIDIA 文档：与 QPC 同基）；
#        脚本会先拿 marker SIMULATION_START 的 t_qpc_us 与同帧 simStartTime 做对齐检查
#        （median delta 应接近 0/常数）。
# ============================================================================
import bisect, csv, os, statistics, sys

def pct(a, q):
    if not a: return float('nan')
    s = sorted(a)
    return s[min(len(s)-1, max(0, int(q*len(s))))]

def med(a):
    return statistics.median(a) if a else float('nan')

def load_reflex(path):
    markers = []           # (t_us, name, frame)
    lat = {}               # frame -> dict of fields (times in us)
    lat_rows = []          # newest log rows in order (may contain dup frames)
    errs = []
    if not os.path.isfile(path): return markers, lat_rows, errs
    with open(path, newline='', encoding='utf-8', errors='replace') as f:
        for r in csv.DictReader(f):
            k = r.get('kind','')
            d = r.get('detail','')
            try: t = int(r.get('t_qpc_us','0') or 0)
            except ValueError: continue
            if k == 'marker':
                kv = dict(p.split('=',1) for p in d.split() if '=' in p)
                markers.append((t, kv.get('name',''), int(kv.get('frame','0') or 0)))
            elif k == 'get_latency':
                kv = {}
                for p in d.split():
                    if '=' in p:
                        a,b = p.split('=',1)
                        try: kv[a] = int(b)
                        except ValueError: pass
                fid = kv.get('frame',0)
                if fid: lat[fid] = kv
                lat_rows.append((t, kv))
            elif k == 'get_latency_err':
                errs.append(d)
    return markers, lat_rows, errs

def main():
    if len(sys.argv) < 2:
        print('usage: analyze_latency_ledger.py <log_dir>'); return 2
    d = sys.argv[1]
    rs = os.path.join(d, 'reflex_sleep.csv')
    if not os.path.isfile(rs):
        alt = os.path.join(d, '2077', 'reflex_sleep.csv')
        if os.path.isfile(alt): rs = alt
    markers, lat_rows, errs = load_reflex(rs)
    print('== reflex_sleep:', rs, 'markers=', len(markers), 'get_latency_rows=', len(lat_rows), 'errs=', len(errs))
    if errs: print('  get_latency_err:', errs[:3])

    # ---- 1) driver GetLatency timeline ----
    fields = ['input','sim_s','sim_e','submit_s','submit_e','present_s','present_e',
              'drv_s','drv_e','osq_s','osq_e','gpu_s','gpu_e']
    segs = {
        'input→simStart': ('input','sim_s'),
        'simStart→simEnd': ('sim_s','sim_e'),
        'simEnd→submitStart': ('sim_e','submit_s'),
        'submitStart→submitEnd': ('submit_s','submit_e'),
        'submitEnd→presentStart': ('submit_e','present_s'),
        'presentStart→presentEnd': ('present_s','present_e'),
        'presentEnd→drvStart': ('present_e','drv_s'),
        'drvStart→drvEnd': ('drv_s','drv_e'),
        'drvEnd→osqStart': ('drv_e','osq_s'),
        'osqStart→osqEnd': ('osq_s','osq_e'),
        'presentEnd→gpuStart': ('present_e','gpu_s'),
        'gpuStart→gpuEnd': ('gpu_s','gpu_e'),
        'presentEnd→gpuEnd': ('present_e','gpu_e'),
        'input→gpuEnd': ('input','gpu_e'),
        'input→osqEnd': ('input','osq_e'),
        'simStart→presentEnd': ('sim_s','present_e'),
        'input→presentEnd': ('input','present_e'),
    }
    vals = {k: [] for k in segs}
    gpu_active, gpu_frame, cross, ai = [], [], [], []
    seen = {}
    for t, kv in lat_rows:
        fid = kv.get('frame',0)
        if fid: seen[fid] = kv
    for fid, kv in sorted(seen.items()):
        for name,(a,b) in segs.items():
            if kv.get(a,0) and kv.get(b,0) and kv[b] >= kv[a]:
                vals[name].append((kv[b]-kv[a])/1000.0)
        if kv.get('gpu_active_us'): gpu_active.append(kv['gpu_active_us']/1000.0)
        if kv.get('gpu_frame_us'): gpu_frame.append(kv['gpu_frame_us']/1000.0)
        if kv.get('cross_us'): cross.append(kv['cross_us']/1000.0)
        if kv.get('ai_us'): ai.append(kv['ai_us']/1000.0)
    if seen:
        print('\n-- driver GetLatency timeline (frames=%d, ms) --' % len(seen))
        for name in segs:
            a = vals[name]
            if a:
                print('  %-24s n=%5d mean %7.2f p50 %7.2f p90 %7.2f' % (name, len(a), statistics.mean(a), med(a), pct(a,0.9)))
        for name,a in (('gpu_active_ms',gpu_active),('gpu_frame_ms',gpu_frame),('cross_us→ms',cross),('ai_us→ms',ai)):
            if a: print('  %-24s p50 %7.2f p90 %7.2f' % (name, med(a), pct(a,0.9)))
        # clock alignment check vs our marker SIMULATION_START
        sim_marker = {}
        for t, name, fid in markers:
            if name == 'SIMULATION_START' and fid and fid not in sim_marker:
                sim_marker[fid] = t
        deltas = []
        for fid, kv in seen.items():
            if fid in sim_marker and kv.get('sim_s'):
                deltas.append((kv['sim_s'] - sim_marker[fid])/1000.0)
        if deltas:
            print('  clock check: getLatency.sim_s - marker.SIM_START p50 %.3f ms (n=%d)' % (med(deltas), len(deltas)))

    # ---- 2) TRIGGER_FLASH -> markers ----
    by_frame = {}
    for t, name, fid in markers:
        if fid: by_frame.setdefault(fid, {})[name] = t
    flashes = [(t, fid) for t, name, fid in markers if name == 'TRIGGER_FLASH']
    if flashes:
        rel = {'flash→SIMULATION_START':[], 'flash→RENDERSUBMIT_START':[], 'flash→PRESENT_END':[]}
        for t, fid in flashes:
            mf = by_frame.get(fid, {})
            for name, tgt in (('flash→SIMULATION_START','SIMULATION_START'),
                              ('flash→RENDERSUBMIT_START','RENDERSUBMIT_START'),
                              ('flash→PRESENT_END','PRESENT_END')):
                if tgt in mf and mf[tgt] >= t:
                    rel[name].append((mf[tgt]-t)/1000.0)
        print('\n-- TRIGGER_FLASH frames=%d (ms, flash event marker only) --' % len(flashes))
        for k,a in rel.items():
            if a: print('  %-26s n=%3d p50 %7.2f p90 %7.2f' % (k, len(a), med(a), pct(a,0.9)))

    # ---- 3) consumer side ----
    wp = os.path.join(d, 'wgc_trace.csv')
    if os.path.isfile(wp):
        W = list(csv.DictReader(open(wp, newline='', encoding='utf-8', errors='replace')))
        pickup_sys, cap_arr = [], []
        by_fid = {}
        by_fid_sr = {}
        for r in W:
            if r.get('marker_ok') != '1': continue
            try:
                pk = int(r['pickup_qpc_us']); sr = int(r['sysrel_us']); fid = int(r['frame_id'])
            except Exception: continue
            pickup_sys.append((pk-sr)/1000.0)
            if fid:
                by_fid.setdefault(fid, []).append(pk)
                by_fid_sr.setdefault(fid, []).append(sr)
        if pickup_sys:
            print('\n-- WGC consumer (n=%d) --' % len(pickup_sys))
            print('  pickup-sysrel p50 %.2f p90 %.2f ms' % (med(pickup_sys), pct(pickup_sys,0.9)))
        # cap_fid -> pickup -> real present (flip_trace)
        fp = os.path.join(d, 'flip_trace.csv')
        if os.path.isfile(fp):
            pp = []
            for r in csv.DictReader(open(fp, newline='', encoding='utf-8', errors='replace')):
                try:
                    if int(r.get('is_real','0')) != 1: continue
                    fid = int(r.get('cap_fid','0') or 0)
                    if not fid or fid not in by_fid: continue
                    tp = int(r['t_present_us'])
                    # last pickup of this colour frame before real present
                    cands = [x for x in by_fid[fid] if x <= tp + 2000]
                    if not cands: continue
                    pp.append((tp - max(cands))/1000.0)
                except Exception: pass
            if pp:
                print('  pickup→realPresent p50 %.2f p90 %.2f ms (n=%d, joined by cap_fid)' % (med(pp), pct(pp,0.9), len(pp)))
            # ★ 2026-12-22（方案 A）：gen0 口径 + 新列（t_pcall_us / cs_ready_us）
            #   pickup→gen0 PresentStart（t_pcall_us，列缺失时为 nan）、pickup→gen0 flip(t_present_us)、
            #   gen0→real flip、pickup→ready(cs_ready_us)、ready→gen0 PresentStart。
            by_fid_rows = {}
            for r in csv.DictReader(open(fp, newline='', encoding='utf-8', errors='replace')):
                try:
                    fid = int(r.get('cap_fid','0') or 0)
                    if not fid: continue
                    by_fid_rows.setdefault(fid, []).append(r)
                except Exception: pass
            g0_pc, g0_fl, g0_real, pk_rdy, rdy_pc = [], [], [], [], []
            g0_sr, real_sr, pc_fl = [], [], []
            for fid, rows in by_fid_rows.items():
                if fid not in by_fid or not rows: continue
                try:
                    rows = sorted(rows, key=lambda r: int(r.get('frame_in_batch','0')))
                    g0 = rows[0]; real = rows[-1]
                    tp0 = int(g0['t_present_us'])
                    tpr = int(real['t_present_us'])
                    cands = [x for x in by_fid[fid] if x <= tp0 + 2000]
                    if not cands: continue
                    pk = max(cands)
                    g0_fl.append((tp0 - pk)/1000.0)
                    g0_real.append((tpr - tp0)/1000.0)
                    # ★ 2026-12-22（WGC 排查）：从 sysrel（游戏帧显示时间）直接到消费端 flip 的整段延迟，
                    #   以及 PresentStart(t_pcall_us)→flip（呈现队列阻塞），用于游戏原生限帧实验。
                    candsr = [x for x in by_fid_sr.get(fid, []) if x <= tp0 + 2000]
                    if candsr:
                        sr = max(candsr)
                        g0_sr.append((tp0 - sr)/1000.0)
                        real_sr.append((tpr - sr)/1000.0)
                    pc = g0.get('t_pcall_us','')
                    rdy = g0.get('cs_ready_us','')
                    if pc and int(pc) > 0:
                        g0_pc.append((int(pc) - pk)/1000.0)
                        pc_fl.append((tp0 - int(pc))/1000.0)
                        if rdy and int(rdy) > 0:
                            pk_rdy.append((int(rdy) - pk)/1000.0)
                            rdy_pc.append((int(pc) - int(rdy))/1000.0)
                except Exception: pass
            if g0_pc:
                print('  pickup→gen0 PresentStart p50 %.2f p90 %.2f ms (n=%d, t_pcall_us)'
                      % (med(g0_pc), pct(g0_pc,0.9), len(g0_pc)))
            if g0_fl:
                print('  pickup→gen0 flip      p50 %.2f p90 %.2f ms (n=%d)' % (med(g0_fl), pct(g0_fl,0.9), len(g0_fl)))
                print('  gen0→real flip        p50 %.2f p90 %.2f ms' % (med(g0_real), pct(g0_real,0.9)))
            if g0_sr:
                print('  sysrel→gen0 flip      p50 %.2f p90 %.2f ms (n=%d)' % (med(g0_sr), pct(g0_sr,0.9), len(g0_sr)))
                print('  sysrel→real flip      p50 %.2f p90 %.2f ms' % (med(real_sr), pct(real_sr,0.9)))
            if pc_fl:
                print('  gen0 PresentStart→flip p50 %.2f p90 %.2f ms' % (med(pc_fl), pct(pc_fl,0.9)))
            if pk_rdy:
                print('  pickup→batch ready    p50 %.2f p90 %.2f ms (n=%d, cs_ready_us = async submit 时刻)'
                      % (med(pk_rdy), pct(pk_rdy,0.9), len(pk_rdy)))
                print('  ready→gen0 PresentStart p50 %.2f p10 %.2f ms' % (med(rdy_pc), pct(rdy_pc,0.1)))
    return 0

if __name__ == '__main__':
    sys.exit(main())
