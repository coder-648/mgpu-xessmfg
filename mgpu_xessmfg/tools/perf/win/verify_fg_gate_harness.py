#!/usr/bin/env python3
"""verify_fg_gate_harness.py — 复现台 FG 门控场景族（82）自动判定。

读取一次场景运行的日志目录（prod_console.log / harness_consumer.log /
xess_mfg_producer.log / run_meta.txt），输出关键指标并按 tag 做 PASS/FAIL 判定。

用法：
  python verify_fg_gate_harness.py --dir E:\\mgpu_trackb_test\\logs\\scenarios\\gate_flap_fast
  python verify_fg_gate_harness.py --dir ... --tag gate_flap_fast
  python verify_fg_gate_harness.py --dir ... --json
退出码 0=PASS，1=FAIL。
"""
import argparse
import json
import os
import re
import statistics
import sys


def _read(path):
    if not path or not os.path.isfile(path):
        return ''
    with open(path, 'rb') as f:
        return f.read().decode('utf-8', errors='replace')


def _re_ints(s, pat):
    return [int(m) for m in re.findall(pat, s)]


def _re_floats(s, pat):
    return [float(m) for m in re.findall(pat, s)]


def collect(rdir):
    prod = _read(os.path.join(rdir, 'prod_console.log'))
    cons = _read(os.path.join(rdir, 'harness_consumer.log'))
    plog = _read(os.path.join(rdir, 'xess_mfg_producer.log'))
    meta = _read(os.path.join(rdir, 'run_meta.txt'))
    tag = ''
    m = re.search(r'^tag=(.*)$', meta, re.M)
    if m:
        tag = m.group(1).strip()
    d = {'dir': rdir, 'tag': tag}

    # ---- producer console = fr_harness (fake fakerFG + FgGovernor) ----
    d['gov_init'] = bool(re.search(r'\[harness\] FgGovernor on \(pid=\d+ epoch=\d+', prod))
    m = re.search(r'\[harness\] FgGovernor on[^\r\n]*', prod)
    d['gov_prod_driver'] = bool(m and '[prod]' in m.group(0))
    d['on_edges'] = [(float(t), int(e)) for t, e in
                     re.findall(r'\[harness\] gov: FG on t=([\d.]+)s epoch=(\d+)', prod)]
    d['off_edges'] = [(float(t), int(e)) for t, e in
                      re.findall(r'\[harness\] gov: FG off \([^)]*\) t=([\d.]+)s epoch=(\d+)', prod)]
    # ★ 2026-12-25（82）：stall 期间 harness 主循环暂停，边沿只出现在生产 FgGovernor 日志里；
    #   从 `[harness][gov] fg_governor: FG on/off` 补全 epoch 集合（与 harness gov 行去重）。
    d['gov_on_epochs'] = _re_ints(prod, r'\[harness\]\[gov\] fg_governor: FG on \(epoch=(\d+)')
    d['gov_off_epochs'] = _re_ints(prod, r'\[harness\]\[gov\] fg_governor: FG off \([^)]*\) -> 1X \(epoch=(\d+)\)')
    d['active_edges'] = [(float(t), int(e)) for e, t in
                         re.findall(r'\[harness\] gov: ACTIVE epoch=(\d+) '
                                    r'\(worker\+producer ready\) t=([\d.]+)s', prod)]
    d['stalls'] = [(float(t), int(ms)) for t, ms in
                   re.findall(r'\[harness\] stall start t=([\d.]+)s dur=(\d+)ms', prod)]
    d['stall_ends'] = _re_floats(prod, r'\[harness\] stall end t=([\d.]+)s')
    m = re.search(r'\[harness\] 完成：发布 (\d+) 帧', prod)
    done_n = int(m.group(1)) if m else 0
    sent_n = max(_re_ints(prod, r'\[harness\] sent (\d+)  t='), default=0)
    d['harness_done'] = done_n
    d['harness_sent'] = sent_n
    d['harness_published'] = max(done_n, sent_n)
    m = re.search(r'\[harness\] gov: exit -> FG off \(epoch=(\d+)\) on_edges=(\d+) off_edges=(\d+)', prod)
    d['harness_exit'] = tuple(int(x) for x in m.groups()) if m else None

    # ---- consumer log = supervisor + workers ----
    d['sup_on'] = '[supervisor] on (FgLink epoch supervisor)' in cons
    d['spawns'] = [(int(e), int(p)) for e, p in
                   re.findall(r'\[supervisor\] spawn worker epoch=(\d+) pid=(\d+)', cons)]
    d['sup_active'] = _re_ints(cons, r'\[supervisor\] epoch=(\d+) ACTIVE')
    d['sup_cold'] = {int(e): int(ms) for e, ms in
                     re.findall(r'\[supervisor\] cold epoch=(\d+) spawn_to_active=(\d+)ms', cons)}
    d['stops'] = _re_ints(cons, r'\[supervisor\] stop worker epoch=(\d+)')
    d['worker_exit'] = [(int(e), int(rc)) for e, rc in
                        re.findall(r'\[supervisor\] worker epoch=(\d+) exit rc=(\d+)', cons)]
    d['crash_retries'] = [(int(rc), int(ran), int(n), int(bo)) for rc, ran, n, bo in
                          re.findall(r'\[supervisor\] worker crashed rc=(\d+) \(ran=(\d+)ms\) '
                                     r'-> retry (\d+)/5 after (\d+)ms', cons)]
    d['worker_hello'] = _re_ints(cons, r'\[host\] worker HELLO epoch=(\d+)')
    d['worker_ready'] = _re_ints(cons, r'\[host\] worker READY epoch=(\d+)')
    d['wgc_off43'] = len(re.findall(r'-> close consumer \(exit 43', cons))
    cold_workers = []
    cur_ep = None
    for line in cons.splitlines():
        m = re.search(r'\[host\] worker HELLO epoch=(\d+)', line)
        if m:
            cur_ep = int(m.group(1))
            cold_workers.append({'epoch': cur_ep, 'stages': []})
            continue
        m = re.search(r'\[host\] cold (\w+)\s+\+(\d+)ms', line)
        if m and cold_workers:
            cold_workers[-1]['stages'].append((m.group(1), int(m.group(2))))
    cold_by_epoch = {}
    for w in cold_workers:
        cold_by_epoch.setdefault(w['epoch'], []).extend(w['stages'])
    d['cold_by_epoch'] = cold_by_epoch
    d['cold_workers'] = cold_workers
    # starve / 1X 指标
    d['stream_starve'] = len(re.findall(r'\[host\] stream starve -> 1X', cons))
    d['ring_starve'] = len(re.findall(r'\[host\] ring starve -> 1X', cons))
    d['pub_stall'] = len(re.findall(r'\[host\] pub stall .*? -> 1X', cons))
    d['slot_fence_stall'] = len(re.findall(r'\[host\] slot fence stalled', cons))
    d['starve_ms'] = _re_ints(cons, r'\[host\] (?:stream|ring) resumed after starve \((\d+)ms\)')
    d['fg1x_enter'] = len(re.findall(r'\[host\] 1X: fg_enabled=0 -> FG off', cons))
    d['fg1x_ms'] = _re_ints(cons, r'\[host\] FG on: fg_enabled=\d+ -> k=\d+ \(1X exit[^)]*1x_ms=(\d+)\)')
    d['device_removed'] = len(re.findall(r'device removed', cons, re.I))
    pair2 = re.findall(r'\[pair2\][^\r\n]*strict:[^\r\n]*?->\s*([\d.]+)%', cons)
    d['pair2'] = [float(x) for x in pair2]
    d['real_at_present'] = _re_floats(cons, r'\[lat\][^\r\n]*real_at_present=([\d.]+)ms')
    d['wgc_cap'] = _re_floats(cons, r'\[lat\][^\r\n]*wgc_cap=([\d.]+)ms')
    rates = []
    for m in re.finditer(r'\[host\] rate=\d+[^\r\n]*in=([\d.]+)[^\r\n]*out_decl=([\d.]+) '
                         r'out_meas=([\d.]+)[^\r\n]*', cons):
        rates.append((float(m.group(1)), float(m.group(2)), float(m.group(3))))
    d['rates'] = rates

    # ---- producer log ----
    d['producer_ready_epochs'] = _re_ints(plog, r'producer_ready_epoch=(\d+) \(layout ready\)')
    d['producer_adopted'] = len(re.findall(r'worker epoch/session adopted', plog))
    d['no_consumer_lines'] = len(re.findall(r'prod: no consumer \(hb', plog))
    tstamps = [int(t) for t in re.findall(r'\[(\d+)\] prod: no consumer \(hb', plog)]
    wins = []
    for t in tstamps:
        if wins and t - wins[-1][1] <= 1500:
            wins[-1][1] = t
        else:
            wins.append([t, t])
    d['no_consumer_windows'] = wins
    pubs = [int(x) for x in re.findall(r'metrics:[^\r\n]*? pub=(\d+)', plog)]
    d['pub_sum'] = sum(pubs)
    d['pub_lines'] = sum(1 for x in pubs if x > 0)
    d['nocon_metric_lines'] = len(re.findall(r'metrics:[^\r\n]*skip\([^)]*\bnocon=1\b', plog))
    d['plan_idle'] = len(re.findall(r'prod: no consumer transport plan -> idle', plog))

    d['out_meas_mean'] = statistics.mean(r[2] for r in rates) if rates else 0.0
    d['out_meas_min'] = min((r[2] for r in rates), default=0.0)
    d['in_mean'] = statistics.mean(r[0] for r in rates) if rates else 0.0
    d['real_at_present_mean'] = statistics.mean(d['real_at_present']) if d['real_at_present'] else 0.0
    d['starve_ms_max'] = max(d['starve_ms'], default=0)
    d['starve_ms_sum'] = sum(d['starve_ms'])
    d['fg1x_ms_max'] = max(d['fg1x_ms'], default=0)
    return d


def judge(d):
    tag = d['tag']
    fails, passes = [], []

    def ok(msg):
        passes.append(msg)

    def bad(msg):
        fails.append(msg)

    # ---- 通用硬判据 ----
    if d['gov_init']:
        ok('FgGovernor init')
    else:
        bad('缺 [harness] FgGovernor on')
    if d['harness_published'] > 0:
        ok('harness 发布 %d 帧' % d['harness_published'])
    else:
        bad('harness 发布 0 帧')
    if d['sup_on']:
        ok('consumer supervisor on')
    else:
        bad('缺 supervisor on')
    if d['spawns']:
        ok('spawn workers=%d' % len(d['spawns']))
    else:
        bad('从未 spawn worker')
    if d['sup_active']:
        ok('ACTIVE epochs=%s' % d['sup_active'])
    else:
        bad('从未 ACTIVE')
    if d['device_removed'] == 0:
        ok('无 device removed')
    else:
        bad('device removed x%d' % d['device_removed'])
    if d['pub_sum'] > 30:
        ok('producer pub_sum=%d' % d['pub_sum'])
    else:
        bad('producer pub_sum=%d 过低(pub 没前进)' % d['pub_sum'])
    if d['real_at_present']:
        ok('real_at_present mean=%.1fms n=%d' % (d['real_at_present_mean'],
                                                  len(d['real_at_present'])))

    on_set = {e for _, e in d['on_edges']} | set(d.get('gov_on_epochs', []))
    off_set = {e for _, e in d['off_edges']} | set(d.get('gov_off_epochs', []))
    n_on, n_off = len(on_set), len(off_set)
    n_stop, n_spawn = len(d['stops']), len(d['spawns'])
    n_active, n_crash = len(d['sup_active']), len(d['crash_retries'])
    exits = d['worker_exit']
    bad_rc = [(e, rc) for e, rc in exits if rc not in (0, 42, 43)]
    n_rc43 = sum(1 for _, rc in exits if rc == 43)
    starve_any = d['stream_starve'] + d['ring_starve'] + d['pub_stall'] + d['fg1x_enter']

    if tag in ('gate_flap_fast', 'gate_flap_burst'):
        if n_on >= 1:
            ok('FG on 边沿=%d' % n_on)
        else:
            bad('无 FG on 边沿')
        if n_off == 0 and n_stop == 0 and n_spawn == 1 and n_crash == 0:
            ok('软宽限生效：off=%d stop=%d spawn=%d crash=%d' % (n_off, n_stop, n_spawn, n_crash))
        else:
            bad('短 off 抖动不应停/重启 worker：off=%d stop=%d spawn=%d crash=%d'
                % (n_off, n_stop, n_spawn, n_crash))
        if bad_rc:
            bad('worker 退出码异常 %s' % bad_rc)
        else:
            ok('worker 退出码规整 %s' % exits)
        if starve_any > 0:
            ok('短 off 期间 starve/1X：stream=%d ring=%d pub=%d 1x=%d'
               % (d['stream_starve'], d['ring_starve'], d['pub_stall'], d['fg1x_enter']))
        else:
            print('[info] 短 off 期间未见 starve/1X')

    elif tag in ('gate_flap_long', 'menu_burst'):
        if n_on >= 2 and n_off >= 1:
            ok('FG on/off 边沿=%d/%d' % (n_on, n_off))
        else:
            bad('FG 边沿不足 on/off=%d/%d（期望 >=2/>=1）' % (n_on, n_off))
        if n_spawn >= 2 and (n_stop + n_rc43) >= 1 and n_active >= 2:
            ok('硬重启路径：spawn=%d stop=%d exit43=%d active=%d'
               % (n_spawn, n_stop, n_rc43, n_active))
        else:
            bad('未观测到完整停/重启链：spawn=%d stop=%d exit43=%d active=%d'
                % (n_spawn, n_stop, n_rc43, n_active))
        if not bad_rc and n_crash == 0:
            ok('worker 退出码规整 %s' % exits)
        else:
            bad('worker 退出异常 bad_rc=%s crash=%d' % (bad_rc, n_crash))
        if starve_any > 0:
            ok('starve/1X：stream=%d ring=%d pub=%d 1x=%d max_starve=%dms'
               % (d['stream_starve'], d['ring_starve'], d['pub_stall'],
                  d['fg1x_enter'], d['starve_ms_max']))

    elif tag == 'loading_stall':
        if d['stalls']:
            ok('stall windows=%s' % d['stalls'])
        else:
            bad('未命中 HARNESS_PRESENT_STALL_SCRIPT 窗口')
        if n_off >= 1 and n_on >= 2:
            ok('stall 触发 FG off/on 边沿=%d/%d' % (n_on, n_off))
        else:
            bad('stall 后期望 off->on 边沿，实际 on/off=%d/%d' % (n_on, n_off))
        if n_spawn >= 2 and n_active >= 2 and (n_stop + n_rc43) >= 1 and not bad_rc:
            ok('stall 后恢复：spawn=%d active=%d stop=%d exit43=%d exits=%s'
               % (n_spawn, n_active, n_stop, n_rc43, exits))
        else:
            bad('stall 后恢复不足：spawn=%d active=%d stop=%d exit43=%d bad_rc=%s'
                % (n_spawn, n_active, n_stop, n_rc43, bad_rc))
        if starve_any > 0:
            ok('stall 期间 starve/1X：stream=%d ring=%d pub=%d 1x=%d max_starve=%dms fg1x=%dms'
               % (d['stream_starve'], d['ring_starve'], d['pub_stall'], d['fg1x_enter'],
                  d['starve_ms_max'], d['fg1x_ms_max']))
        elif d['out_meas_min'] < 60.0:
            ok('stall 期间输出跌到 1X（out_real_min=%.1f）' % d['out_meas_min'])
        else:
            print('[info] stall 期间未观测到 starve/1X，out_real_min=%.1f' % d['out_meas_min'])

    elif tag == 'size_switch':
        rc42 = sum(1 for _, rc in exits if rc == 42)
        if rc42 >= 1:
            ok('layout change exit 42 x%d（respawn 路径）' % rc42)
        else:
            bad('未观测到 exit 42（size 切换未触发重排？）')
        if n_spawn >= 2 and n_active >= 2 and not bad_rc and n_crash == 0:
            ok('size_switch 恢复：spawn=%d active=%d exits=%s' % (n_spawn, n_active, exits))
        else:
            bad('size_switch 恢复不足：spawn=%d active=%d crash=%d bad_rc=%s'
                % (n_spawn, n_active, n_crash, bad_rc))

    elif tag == 'consumer_kill':
        if n_crash >= 1:
            ok('worker 被杀后 crash-retry 生效 x%d（%s）' % (n_crash, d['crash_retries']))
        else:
            bad('未观测到 worker crashed -> retry 日志（kill 未命中 worker？）')
        if n_spawn >= 2 and n_active >= 2:
            ok('kill 后重启并恢复 ACTIVE：spawn=%d active=%d' % (n_spawn, n_active))
        else:
            bad('kill 后未恢复：spawn=%d active=%d' % (n_spawn, n_active))
        # 被强杀的 worker 退出码本来就是非 0/42/43（rc=1）；由 crash-retry 吸收即可。
        ok('worker 退出码（含被 kill 非规整码，已重试）%s' % exits)
        after = [rc for _, rc in exits[1:]]
        if after and all(rc in (0, 42, 43) for rc in after):
            ok('重启后 worker 退出码规整 %s' % after)

    else:
        if n_crash == 0 and not bad_rc:
            ok('通用：无异常退出')
        else:
            bad('存在异常退出 crash=%d bad_rc=%s' % (n_crash, bad_rc))

    # ---- 冷启动阶段计时（所有 tag 都报告，作为 make-before-break 基线） ----
    shown = 0
    for w in d.get('cold_workers', []):
        if w['stages']:
            ok('cold epoch=%d: %s' % (w['epoch'],
                                      ' '.join('%s=%d' % kv for kv in w['stages'])))
            shown += 1
            if shown >= 2:
                break
    if not shown:
        for ep, stages in sorted(d['cold_by_epoch'].items()):
            if stages:
                ok('cold epoch=%d: %s' % (ep, ' '.join('%s=%d' % kv for kv in stages)))
                break
    if d['sup_cold']:
        ok('spawn_to_active: ' + ' '.join('e%d=%dms' % (e, ms)
                                          for e, ms in sorted(d['sup_cold'].items())))
    return passes, fails


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--dir', required=True)
    ap.add_argument('--tag', default='')
    ap.add_argument('--json', action='store_true')
    a = ap.parse_args()
    d = collect(a.dir)
    if a.tag:
        d['tag'] = a.tag

    if a.json:
        out = {k: v for k, v in d.items() if k not in ('rates',)}
        print(json.dumps(out, ensure_ascii=False, indent=2, default=str))
        return 0

    on_set = {e for _, e in d['on_edges']} | set(d.get('gov_on_epochs', []))
    off_set = {e for _, e in d['off_edges']} | set(d.get('gov_off_epochs', []))
    print('== gate verify: %s (tag=%s)' % (d['dir'], d['tag']))
    print('  gov: on=%d off=%d active=%d stalls=%s exit=%s epochs_on=%s epochs_off=%s'
          % (len(on_set), len(off_set), len(d['active_edges']),
             d['stalls'], d['harness_exit'], sorted(on_set), sorted(off_set)))
    print('  sup: spawn=%d active=%s stop=%d exit=%s crash_retry=%d cold=%s'
          % (len(d['spawns']), d['sup_active'], len(d['stops']), d['worker_exit'],
             len(d['crash_retries']), d['sup_cold']))
    print('  prod: ready_epochs=%s pub_sum=%d no_consumer_lines=%d nocon_windows=%d '
          'nocon_metric=%d plan_idle=%d'
          % (d['producer_ready_epochs'], d['pub_sum'], d['no_consumer_lines'],
             len(d['no_consumer_windows']), d['nocon_metric_lines'], d['plan_idle']))
    nw = sum((b - a_) for a_, b in d['no_consumer_windows'])
    print('  starve: stream=%d ring=%d pub=%d slotfence=%d starve_ms=%s max=%dms sum=%dms'
          % (d['stream_starve'], d['ring_starve'], d['pub_stall'], d['slot_fence_stall'],
             d['starve_ms'][:8], d['starve_ms_max'], d['starve_ms_sum']))
    print('  1x: enter=%d fg1x_ms=%s max=%dms wgc_off43=%d'
          % (d['fg1x_enter'], d['fg1x_ms'][:8], d['fg1x_ms_max'], d['wgc_off43']))
    if d['rates']:
        print('  rate: windows=%d in_mean=%.1f out_real_mean=%.1f out_real_min=%.1f'
              % (len(d['rates']), d['in_mean'], d['out_meas_mean'], d['out_meas_min']))
    if d['pair2']:
        print('  pair2: last=%.2f%% min=%.2f%% n=%d'
              % (d['pair2'][-1], min(d['pair2']), len(d['pair2'])))
    if d['real_at_present']:
        print('  lat: n=%d real_at_present_mean=%.1fms max=%.1fms wgc_cap_mean=%.1fms'
              % (len(d['real_at_present']), d['real_at_present_mean'],
                 max(d['real_at_present']),
                 statistics.mean(d['wgc_cap']) if d['wgc_cap'] else 0.0))
    for w in d.get('cold_workers', [])[:3]:
        if w['stages']:
            print('  cold epoch=%d: %s' % (w['epoch'],
                                          ' '.join('%s=%d' % kv for kv in w['stages'])))
    if not d.get('cold_workers'):
        for ep, stages in sorted(d['cold_by_epoch'].items()):
            if stages:
                print('  cold epoch=%d: %s' % (ep, ' '.join('%s=%d' % kv for kv in stages)))
    print('  no_consumer_windows(approx): %s (total~%dms)'
          % (d['no_consumer_windows'][:6], nw))

    passes, fails = judge(d)
    for p in passes:
        print('[PASS] ' + p)
    for f in fails:
        print('[FAIL] ' + f)
    print('summary: pass=%d fail=%d' % (len(passes), len(fails)))
    print('RESULT: ' + ('PASS' if not fails else 'FAIL'))
    return 0 if not fails else 1


if __name__ == '__main__':
    sys.exit(main())



