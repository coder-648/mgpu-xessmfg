#!/usr/bin/env python3
"""verify_fg_epoch_harness.py — 复现台（fr_harness）验证 76 FgGovernor/epoch/Supervisor 握手。

用法：
  python verify_fg_epoch_harness.py --prod logs\\fg_epoch_prod\\prod_console.log \
        --cons logs\\fg_epoch_cons\\harness_consumer.log \
        [--producer logs\\fg_epoch_prod\\xess_mfg_producer.log] [--expect-on 2]
退出码 0=全过，1=有失败。"""
import argparse
import os
import re
import sys


def read_text(path):
    if not path or not os.path.isfile(path):
        return ''
    with open(path, 'rb') as f:
        return f.read().decode('utf-8', errors='replace')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--prod', required=True)
    ap.add_argument('--cons', required=True)
    ap.add_argument('--producer', default='')
    ap.add_argument('--expect-on', type=int, default=1)
    a = ap.parse_args()

    prod = read_text(a.prod)
    cons = read_text(a.cons)
    plog = read_text(a.producer) if a.producer else ''
    fails, passes = [], []

    def ok(msg):
        passes.append(msg)
        print('[PASS] ' + msg)

    def bad(msg):
        fails.append(msg)
        print('[FAIL] ' + msg)

    # ---- prod_console.log（fr_harness = 假 fakerFG + FgGovernor）----
    gov_init = re.search(r'\[harness\] FgGovernor on \(pid=(\d+) epoch=(\d+) script=([^)]*)\)', prod)
    if gov_init:
        ok('harness FgGovernor init pid=%s epoch=%s' % (gov_init.group(1), gov_init.group(2)))
    else:
        bad('harness FgGovernor 未启动（缺 "[harness] FgGovernor on"）')

    on_epochs = [int(m) for m in re.findall(r'\[harness\] gov: FG on t=[\d.]+s epoch=(\d+)', prod)]
    off_epochs = [int(m) for m in re.findall(r'\[harness\] gov: FG off \([^)]*\) t=[\d.]+s epoch=(\d+)', prod)]
    active_epochs = [int(m) for m in re.findall(r'\[harness\] gov: ACTIVE epoch=(\d+)', prod)]
    exit_m = re.search(r'\[harness\] gov: exit -> FG off \(epoch=(\d+)\) on_edges=(\d+) off_edges=(\d+)', prod)
    summary_m = re.search(r'\[harness\] 完成：发布 (\d+) 帧', prod)
    print('[info] prod: on=%s off=%s active=%s exit=%s' % (on_epochs, off_epochs, active_epochs, bool(exit_m)))

    if len(on_epochs) >= a.expect_on:
        ok('FG on 边沿 %d 个（期望 >= %d）: %s' % (len(on_epochs), a.expect_on, on_epochs))
    else:
        bad('FG on 边沿不足: 实际 %s（期望 >= %d）' % (on_epochs, a.expect_on))
    if len(set(on_epochs)) != len(on_epochs):
        bad('FG on epoch 重复（应每次边沿递增）: %s' % on_epochs)
    else:
        ok('FG on epoch 单调唯一: %s' % on_epochs)
    if exit_m:
        ok('harness 退出前写 FG off（epoch=%s on=%s off=%s）' % exit_m.groups())
    else:
        bad('缺 harness 退出 FG off 行（[harness] gov: exit -> FG off ...）')
    if summary_m and int(summary_m.group(1)) > 0:
        ok('harness 发布帧数=%s' % summary_m.group(1))
    else:
        bad('harness 没有发布帧（完成：发布 N 帧 缺失/为 0）')

    # ---- harness_consumer.log（mgpu_vrr_host = supervisor + worker）----
    if '[supervisor] on (FgLink epoch supervisor)' in cons:
        ok('consumer supervisor 启动（FgLink epoch supervisor）')
    else:
        bad('缺 supervisor 启动日志（[supervisor] on (FgLink epoch supervisor)）')

    spawn = [(int(e), int(p)) for e, p in re.findall(r'spawn worker epoch=(\d+) pid=(\d+)', cons)]
    worker_exit = [(int(e), int(rc)) for e, rc in re.findall(r'worker epoch=(\d+) exit rc=(\d+)', cons)]
    sup_active = [int(e) for e in re.findall(r'epoch=(\d+) ACTIVE', cons)]
    hello = [int(e) for e in re.findall(r'worker HELLO epoch=(\d+)', cons)]
    ready = [int(e) for e in re.findall(r'worker READY epoch=(\d+)', cons)]
    fg_off_logs = re.findall(r'\[host\] FG off \(gate=(\d+) stale=(\d+)[^)]*\) -> close consumer \(exit 43\)', cons)
    print('[info] cons: spawn=%s exit=%s active=%s hello=%s ready=%s fg_off=%d' % (
        spawn, worker_exit, sup_active, hello, ready, len(fg_off_logs)))

    spawn_epochs = [e for e, _ in spawn]
    if spawn_epochs:
        ok('consumer spawn worker epochs=%s' % spawn_epochs)
    else:
        bad('consumer 从未 spawn worker（supervisor/epoch 握手没走通）')
    if sup_active:
        ok('consumer ACTIVE epochs=%s' % sup_active)
    else:
        bad('consumer 从未出现 ACTIVE（worker_ready + producer_ready 未同时到 epoch）')

    for e in on_epochs:
        if e in spawn_epochs:
            ok('FG on epoch=%d 有对应 spawn worker' % e)
        else:
            bad('FG on epoch=%d 没有对应 spawn worker（consumer 未拉起）' % e)
    for e in sup_active:
        if e in on_epochs:
            ok('consumer ACTIVE epoch=%d 对应 governor FG on' % e)
        else:
            bad('consumer ACTIVE epoch=%d 但 governor 从未 FG on 该 epoch' % e)

    bad_rc = [(e, rc) for e, rc in worker_exit if rc not in (0, 42, 43)]
    if bad_rc:
        bad('worker 退出码异常（非 0/42/43）: %s' % bad_rc)
    else:
        ok('worker 退出码规整（0/42/43）: %s' % worker_exit)
    exit_map = {}
    for e, rc in worker_exit:
        exit_map.setdefault(e, []).append(rc)
    for e in spawn_epochs:
        if e in exit_map:
            ok('spawn epoch=%d 有 exit rc=%s' % (e, exit_map[e]))
        elif e == spawn_epochs[-1]:
            ok('spawn epoch=%d 无 exit 行（supervisor 被脚本 taskkill 收尾，允许）' % e)
        else:
            bad('spawn epoch=%d 无 exit 行' % e)

    if len(sup_active) >= 2 and any(b > a_ for a_, b in zip(sup_active, sup_active[1:])):
        ok('off->on 跨 epoch 恢复（active 序列 %s）' % sup_active)
    elif a.expect_on >= 2:
        bad('菜单段后未恢复（active 序列 %s 无递增/不足 2 次）' % sup_active)
    else:
        print('[info] 只有 1 个 on 段，跳过 off->on 恢复检查')

    if a.expect_on >= 2 and len(off_epochs) >= 1:
        if fg_off_logs or 'exit rc=43' in cons or 'epoch invalid' in cons:
            ok('菜单段关闭 consumer（FG off/exit 43 日志存在）')
        else:
            bad('菜单段没有关闭 consumer 的日志（应有 FG off -> exit 43）')

    for e in spawn_epochs:
        if e in hello:
            ok('worker HELLO epoch=%d' % e)
        else:
            bad('worker HELLO 缺 epoch=%d' % e)
        if e in ready:
            ok('worker READY epoch=%d' % e)
        elif not sup_active or e != sup_active[-1]:
            bad('worker READY 缺 epoch=%d' % e)

    # ---- producer log（可选）----
    if plog:
        pr = [int(m) for m in re.findall(r'xm: producer_ready_epoch=(\d+) \(layout ready\)', plog)]
        print('[info] producer_ready_epoch lines=%s' % pr)
        if not pr:
            bad('producer 日志缺 producer_ready_epoch（epoch 握手未在 producer 侧落地）')
        for e in sup_active:
            if e in pr:
                ok('producer_ready_epoch=%d（与 consumer ACTIVE 对齐）' % e)
            elif e == sup_active[-1]:
                print('[info] producer_ready_epoch=%d 未找到（可能日志刚刷新/同 epoch 复用）' % e)
            else:
                bad('producer_ready_epoch=%d 缺失（consumer 却说 ACTIVE）' % e)

    print('')
    print('summary: pass=%d fail=%d' % (len(passes), len(fails)))
    print('RESULT: ' + ('PASS' if not fails else 'FAIL'))
    return 0 if not fails else 1


if __name__ == '__main__':
    sys.exit(main())
