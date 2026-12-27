#!/usr/bin/env python3
# -*- coding: utf-8 -*-
# ============================================================================
#  tools/perf/win/analyze_reflex_trace.py — Step 0 延迟/Reflex 观测分析（docs/rewrite/70）
#
#  用法: python analyze_reflex_trace.py <log_dir_or_csv> [more ...]
#     · 给目录：自动找 reflex_sleep.csv / reflex_markers.csv / lim_trace.csv / events_producer.csv
#     · 给文件：按文件名判断类型
#  输出：Reflex Sleep 分布（vs lim_trace 的限帧 wait）/ present_done 阻塞 /
#        PCL 或 NvAPI marker 的 Sim→Submit→Present 时间线 / GetLatency 最近帧分段。
#  只读 CSV，不改任何东西。
# ============================================================================
import csv
import os
import sys
from collections import defaultdict


def pct(vals, q):
    if not vals:
        return 0.0
    a = sorted(vals)
    i = int(q * (len(a) - 1))
    if i < 0:
        i = 0
    if i >= len(a):
        i = len(a) - 1
    return a[i]


def kv_parse(detail):
    # detail 用空格分隔 key=value（CSV 列内不能再有裸逗号）；也兼容逗号。
    out = {}
    for part in detail.replace(',', ' ').split():
        if '=' in part:
            k, v = part.split('=', 1)
            out[k.strip()] = v.strip()
    return out


def as_int(s, d=0):
    try:
        return int(s)
    except Exception:
        return d


def find_in_dir(d):
    names = ['reflex_sleep.csv', 'reflex_markers.csv', 'lim_trace.csv',
             'events_producer.csv', 'present_trace.csv']
    out = []
    for n in names:
        p = os.path.join(d, n)
        if os.path.isfile(p):
            out.append(p)
    if not out:  # log_root/<run>/ 子目录（只往下找一层）
        for sub in sorted(os.listdir(d)):
            sp = os.path.join(d, sub)
            if os.path.isdir(sp):
                for n in names:
                    p = os.path.join(sp, n)
                    if os.path.isfile(p):
                        out.append(p)
    return out


def count_names(it):
    c = defaultdict(int)
    for x in it:
        c[x] += 1
    return dict(c)


def analyze_reflex_sleep(path):
    print('=' * 72)
    print('reflex_sleep.csv :', path)
    if not os.path.isfile(path):
        return
    kinds = defaultdict(int)
    sleeps_by_tid = defaultdict(list)
    sleep_durs = []
    set_modes, sleep_status, reflex_sync, get_lat, api_markers = [], [], [], [], []
    first_t, last_t = None, None
    with open(path, newline='', errors='replace') as f:
        for r in csv.DictReader(f):
            t = as_int(r.get('t_qpc_us'))
            kind = r.get('kind', '')
            kinds[kind] += 1
            if first_t is None:
                first_t = t
            last_t = t
            tid = r.get('thread_id', '?')
            kv = kv_parse(r.get('detail', ''))
            if kind == 'sleep':
                d = as_int(kv.get('dur_us'))
                sleep_durs.append(d)
                sleeps_by_tid[tid].append(d)
            elif kind == 'set_sleep_mode':
                set_modes.append((t, kv))
            elif kind == 'get_sleep_status':
                sleep_status.append((t, kv))
            elif kind == 'set_reflex_sync':
                reflex_sync.append((t, kv))
            elif kind == 'get_latency':
                get_lat.append((t, kv))
            elif kind == 'marker':
                api_markers.append((t, kv.get('type', '?'), kv.get('name', '?'),
                                    kv.get('frame', '?')))
    span_s = ((last_t - first_t) / 1e6) if (first_t is not None and last_t is not None) else 0.0
    print(f'rows: {sum(kinds.values())}  span: {span_s:.1f}s')
    print('kinds:', dict(kinds))
    if sleep_durs:
        n = len(sleep_durs)
        print(f'NvAPI_D3D_Sleep: n={n}  p50={pct(sleep_durs,0.5)/1000.0:.2f}ms '
              f'p90={pct(sleep_durs,0.9)/1000.0:.2f}ms p99={pct(sleep_durs,0.99)/1000.0:.2f}ms '
              f'max={max(sleep_durs)/1000.0:.2f}ms  mean={sum(sleep_durs)/n/1000.0:.2f}ms')
        pct_wall = (100.0 * sum(sleep_durs) / 1e6 / span_s) if span_s > 0 else 0.0
        print(f'  Sleep 合计 {sum(sleep_durs)/1e6:.1f}s / {span_s:.1f}s = {pct_wall:.1f}% 墙钟')
        for tid, vals in sorted(sleeps_by_tid.items(), key=lambda kv: -len(kv[1])):
            print(f'  thread {tid}: n={len(vals)} p50={pct(vals,0.5)/1000.0:.2f}ms')
    else:
        print('NvAPI_D3D_Sleep: 0 行 —— 游戏没调用 / 调用方早于 hook 解析了函数指针 / 该 API 未被使用')
    if set_modes:
        print('SetSleepMode 调用:')
        for t, kv in set_modes[:8]:
            print('  t=%d %s' % (t, kv))
        if len(set_modes) > 8:
            print(f'  ... 共 {len(set_modes)} 次')
    if sleep_status:
        print('GetSleepStatus 最近一次:', sleep_status[-1][1])
    if reflex_sync:
        print('SetReflexSync 调用:', len(reflex_sync), '最近:', reflex_sync[-1][1])
    if get_lat:
        print('GetLatency 调用:', len(get_lat))
        kv = get_lat[-1][1]
        try:
            iss = as_int(kv.get('input'))
            ss, se = as_int(kv.get('sim_s')), as_int(kv.get('sim_e'))
            rs, re_ = as_int(kv.get('submit_s')), as_int(kv.get('submit_e'))
            ps, pe = as_int(kv.get('present_s')), as_int(kv.get('present_e'))
            gs, ge = as_int(kv.get('gpu_s')), as_int(kv.get('gpu_e'))
            print(f'  最近 frame={kv.get("frame")}')
            print(f'  input->sim_s {(ss-iss)/1000.0:.2f}ms  sim {(se-ss)/1000.0:.2f}ms  '
                  f'sim_e->submit_s {(rs-se)/1000.0:.2f}ms  submit {(re_-rs)/1000.0:.2f}ms')
            print(f'  submit_e->present_s {(ps-re_)/1000.0:.2f}ms  present {(pe-ps)/1000.0:.2f}ms  '
                  f'present_e->gpu_s {(gs-pe)/1000.0:.2f}ms  gpu {(ge-gs)/1000.0:.2f}ms  '
                  f'input->present_e {(pe-iss)/1000.0:.2f}ms')
        except Exception:
            pass
    if api_markers:
        print(f'NvAPI marker 行: {len(api_markers)}; 按名称:',
              count_names(m for _, _, m, _ in api_markers))


def analyze_reflex_markers(path):
    print('=' * 72)
    print('reflex_markers.csv :', path)
    if not os.path.isfile(path):
        return
    frames = defaultdict(dict)     # frame_id -> {name: [t...]}
    cnt = defaultdict(int)
    with open(path, newline='', errors='replace') as f:
        for r in csv.DictReader(f):
            name = r.get('name', '?')
            t = as_int(r.get('t_qpc_us'))
            fid = as_int(r.get('frame_id'))
            cnt[name] += 1
            frames[fid].setdefault(name, []).append(t)
    print('rows:', sum(cnt.values()), 'names:', dict(cnt), 'frames:', len(frames))
    fl = sorted(frames.items(), key=lambda kv: min(min(v) for v in kv[1].values()))

    def first(ev, n):
        return min(ev[n]) if ev.get(n) else None

    def last(ev, n):
        return max(ev[n]) if ev.get(n) else None

    spans = defaultdict(list)
    for i, (_, ev) in enumerate(fl):
        def add(key, a, b):
            if a is not None and b is not None and b >= a:
                spans[key].append((b - a) / 1000.0)
        add('SimStart->SimEnd', first(ev, 'SimulationStart'), last(ev, 'SimulationEnd'))
        add('SimEnd->SubmitStart', last(ev, 'SimulationEnd'), first(ev, 'RenderSubmitStart'))
        add('SubmitStart->PresentStart', first(ev, 'RenderSubmitStart'), first(ev, 'PresentStart'))
        add('PresentStart->PresentEnd', first(ev, 'PresentStart'), last(ev, 'PresentEnd'))
        add('SimStart->PresentEnd', first(ev, 'SimulationStart'), last(ev, 'PresentEnd'))
        if i + 1 < len(fl):
            nev = fl[i + 1][1]
            ss_this = first(ev, 'SimulationStart')
            ss_next = first(nev, 'SimulationStart')
            pe_this = last(ev, 'PresentEnd')
            if ss_this is not None and ss_next is not None:
                spans['SimStart->NextSimStart'].append((ss_next - ss_this) / 1000.0)
            if pe_this is not None and ss_next is not None:
                spans['PresentEnd->NextSimStart'].append((ss_next - pe_this) / 1000.0)
    for k, v in spans.items():
        print(f'  {k:26s}: n={len(v):4d} p50={pct(v,0.5):7.2f}ms p90={pct(v,0.9):7.2f}ms'
              f' min={min(v):7.2f} max={max(v):7.2f}')


def analyze_lim_trace(path):
    print('=' * 72)
    print('lim_trace.csv :', path)
    if not os.path.isfile(path):
        return
    waits, ticks, works, engages, n = [], [], [], 0, 0
    with open(path, newline='', errors='replace') as f:
        for r in csv.DictReader(f):
            n += 1
            waits.append(as_int(r.get('wait_act_us')))
            ticks.append(as_int(r.get('tick_us')))
            works.append(as_int(r.get('work_us')))
            engages += as_int(r.get('engage'))
    if n == 0:
        return
    print(f'rows={n}  engage={engages}/{n}  tick p50={pct(ticks,0.5)/1000.0:.2f}ms')
    print(f'limiter wait_act: p50={pct(waits,0.5)/1000.0:.2f}ms '
          f'p90={pct(waits,0.9)/1000.0:.2f}ms p99={pct(waits,0.99)/1000.0:.2f}ms '
          f'max={max(waits)/1000.0:.2f}ms  mean={sum(waits)/n/1000.0:.2f}ms')
    print(f'work_us (entry->prev return): p50={pct(works,0.5)/1000.0:.2f}ms '
          f'p90={pct(works,0.9)/1000.0:.2f}ms')


def analyze_events(path):
    print('=' * 72)
    print('events/present trace :', path)
    if not os.path.isfile(path):
        return
    kinds = defaultdict(int)
    pres = []
    bad = 0
    with open(path, 'rb') as fb:
        first = True
        for raw in fb:
            if b'\x00' in raw:      # 旧版两 DLL 同写一个文件留下的空洞
                bad += 1
                continue
            line = raw.decode('utf-8', 'replace').rstrip('\r\n')
            if first:
                first = False
                if line.startswith('t_us'):
                    continue
            parts = line.split(',', 2)
            if len(parts) < 3:
                continue
            kind = parts[1]
            kinds[kind] += 1
            if kind == 'present_done':
                kv = kv_parse(parts[2])
                pres.append(as_int(kv.get('dur_us')))
    print('kinds:', dict(kinds), ('bad_lines=' + str(bad)) if bad else '')
    if pres:
        print(f'present_done (真实 Present 调用耗时): n={len(pres)} '
              f'p50={pct(pres,0.5)/1000.0:.2f}ms p90={pct(pres,0.9)/1000.0:.2f}ms '
              f'p99={pct(pres,0.99)/1000.0:.2f}ms max={max(pres)/1000.0:.2f}ms')


def main(argv):
    if len(argv) < 2:
        print('usage: analyze_reflex_trace.py <dir_or_csv> ...')
        return 2
    files = []
    for a in argv[1:]:
        if os.path.isdir(a):
            files.extend(find_in_dir(a))
        elif os.path.isfile(a):
            files.append(a)
        else:
            print('skip (not found):', a)
    seen, uniq = set(), []
    for p in files:
        if p not in seen:
            seen.add(p)
            uniq.append(p)
    if not uniq:
        print('no trace csv found')
        return 2
    for p in uniq:
        base = os.path.basename(p).lower()
        if base == 'reflex_sleep.csv':
            analyze_reflex_sleep(p)
        elif base == 'reflex_markers.csv':
            analyze_reflex_markers(p)
        elif base == 'lim_trace.csv':
            analyze_lim_trace(p)
        elif base == 'events_producer.csv':
            analyze_events(p)
        elif base == 'present_trace.csv':
            analyze_events(p)
    print('=' * 72)
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
