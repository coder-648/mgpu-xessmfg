#!/usr/bin/env python3
# -*- coding: utf-8 -*-
# ============================================================================
#  tools/perf/win/analyze_flip_trace.py — P1 翻转级显示真值验收（docs/rewrite/66）
#  用法: python analyze_flip_trace.py <log_root> <tag> [tag...]
#     log_root 例: E:\mgpu_trackb_test\logs\pbz_replay
#
#  ★ 2026-12-21 v2（V9）：判定改为**计数器口径**。
#     v1 用 fs_sync_us 逐 Present 差分判"漏 vblank"不可靠：Present(1,0) 返回早于本帧翻转，
#     每次读 GetFrameStatistics 读到的"最后一次翻转时刻"会重复/跳跃（采样混叠），
#     把正常的 2 次翻转算成一次 16.67ms gap。真正的显示真值是递增量：
#       ΔPresentCount（DWM 完成的新帧数）/ ΔSyncRefreshCount（vblank 数）。
#     → 漏帧/重复帧 = 近贴顶窗口内 ΔRefresh − ΔPresent > 0（该 vblank 没有新帧）。
#
#  检查:
#   1) 批内帧序列 frame_in_batch 是否 0..k-1 完整（坏批计数，硬失败）；
#   2) 近贴顶滑窗（0.5s）计数守恒：lost = ΣΔRefresh − ΣΔPresent（≥2 判 FAIL）；
#   3) 提交节奏：t_present_us 间隔 >1.5 vblank 的次数（提交侧 stall，仅 WARN/记录；
#      翻转队列通常能吸收，不直接等于显示掉帧）；
#   4) 换档 ±0.3s 窗口（k_ceil_request/k_apply_effective/k_display_first）内的
#      计数丢失 + 提交 stall。
#  注意：game-bound（欠供）段 ΔRefresh > ΔPresent 是正常的（输出<120），用 pacing
#        out_est ≥ 108 过滤。
# ============================================================================
import csv, os, sys

VBLANK_MS = 1000.0 / 120.0
THRESH_MS = 1.6 * VBLANK_MS     # 13.33ms：超过视为可疑（正常抖动 p99 ~9.5ms）
NEAR_TOP = 108.0                # pacing out_est ≥ 108 视为近贴顶段（game-bound 段不计 glitch）

def load_pacing(p):
    out = []
    if not os.path.isfile(p):
        return out
    for r in csv.DictReader(open(p, newline='')):
        try:
            out.append((int(r['t_us']), float(r['out_est'])))
        except Exception:
            pass
    return out

def out_at(pac, t_us):
    if not pac:
        return 0.0
    lo, hi = 0, len(pac) - 1
    while lo < hi:
        mid = (lo + hi) // 2
        if pac[mid][0] < t_us:
            lo = mid + 1
        else:
            hi = mid
    best = pac[lo]
    if lo > 0 and abs(pac[lo - 1][0] - t_us) < abs(best[0] - t_us):
        best = pac[lo - 1]
    return best[1]

def out_min(pac, t0, t1):
    """窗口 [t0,t1] 内的最小 out_est（用于排除 game-bound / 1X 段）。"""
    if not pac:
        return 0.0
    import bisect
    ts = [x[0] for x in pac]
    a = max(0, bisect.bisect_left(ts, t0) - 1)
    b = min(len(pac), bisect.bisect_right(ts, t1) + 1)
    if b <= a:
        return out_at(pac, t0)
    return min(x[1] for x in pac[a:b])

def load_events(p):
    out = []
    if not os.path.isfile(p):
        return out
    for r in csv.DictReader(open(p, newline='')):
        # 只把"换档时刻"算入窗口：request / effective / display_first（accept/state 不算）
        if r.get('kind') in ('k_ceil_request', 'k_apply_effective', 'k_display_first'):
            out.append((int(r['t_us']), r['kind']))
    return out

def main():
    if len(sys.argv) < 3:
        print(__doc__); return 1
    root = sys.argv[1]
    rc = 0
    for tag in sys.argv[2:]:
        d = os.path.join(root, tag)
        fp = os.path.join(d, 'flip_trace.csv')
        if not os.path.isfile(fp):
            print('==', tag, 'MISSING flip_trace'); rc = 1; continue
        rows = list(csv.DictReader(open(fp, newline='')))
        if len(rows) < 2:
            print('==', tag, 'few flips'); continue
        ts = [int(r['t_present_us']) for r in rows]
        iv = []
        for a, b in zip(ts, ts[1:]):
            if b > a:
                iv.append((b - a) / 1000.0)
        def pct(v, p):
            if not v: return 0.0
            v2 = sorted(v)
            return v2[min(len(v2) - 1, int(round(p * (len(v2) - 1))))]
        # 批内序列
        bad = 0; batches = 0; i = 0
        while i < len(rows):
            k = int(rows[i]['k'])
            if int(rows[i]['frame_in_batch']) != 0: bad += 1
            j = i; cnt = 0
            while (j < len(rows) and j < i + k and
                   int(rows[j]['frame_in_batch']) == cnt and int(rows[j]['k']) == k):
                cnt += 1; j += 1
            if cnt != k and j < len(rows): bad += 1   # EOF 最后半批（进程被杀）不算
            batches += 1; i = j if j > i else i + 1

        pac = load_pacing(os.path.join(d, 'pacing_trace.csv'))
        ev = load_events(os.path.join(d, 'events_consumer.csv'))
        ev_ts_all = [t for t, _ in ev]

        # ---- 计数器口径的显示真值 ----
        # 每行: (t_us, fs_present, fs_refresh)，只取 fs>0 的稳态部分
        cnt_rows = []
        for r in rows:
            try:
                p = int(r['fs_present'] or 0); rf = int(r['fs_refresh'] or 0)
                t = int(r['t_present_us'])
            except Exception:
                continue
            if p > 0 and rf > 0:
                cnt_rows.append((t, p, rf))
        dP = dR = 0; span_s = 0.0
        if len(cnt_rows) >= 2:
            dP = cnt_rows[-1][1] - cnt_rows[0][1]
            dR = cnt_rows[-1][2] - cnt_rows[0][2]
            span_s = (cnt_rows[-1][0] - cnt_rows[0][0]) / 1e6
        ratio = (dP / dR) if dR > 0 else 0.0

        # 近贴顶滑窗（0.5s）计数守恒：lost = ΔRefresh − ΔPresent（该窗内有 vblank 没新帧）
        #   ★ 启动期跳过（first fs>0 之后 0.5s）：own presenter 首批建链/首帧会有一次
        #     startup 翻转错位（ΔL 只在 t≈0.01–0.04s 出现），不是稳态漏帧。
        WIN_US = 500000
        t_skip = (cnt_rows[0][0] + 500000) if cnt_rows else 0
        # 换档事件窗口只看启动期之后的事件（startup k_apply 不算）
        ev_ts = [t for t in ev_ts_all if t >= t_skip]
        lost_win_max = 0; lost_win_cnt = 0; j = 0
        for i2 in range(len(cnt_rows)):
            t_end = cnt_rows[i2][0]
            if t_end < t_skip:
                continue
            while j < i2 and cnt_rows[j][0] < t_end - WIN_US:
                j += 1
            if i2 - j < 8 or cnt_rows[j][0] < t_skip:   # 窗口起点也要在启动期之后
                continue
            # 窗口内必须始终贴顶（用窗口内 out_est 最小值，排除 game-bound/1X 段）
            if out_min(pac, cnt_rows[j][0], t_end) < NEAR_TOP:
                continue
            lost = (cnt_rows[i2][2] - cnt_rows[j][2]) - (cnt_rows[i2][1] - cnt_rows[j][1])
            if lost > lost_win_max: lost_win_max = lost
            if lost >= 1: lost_win_cnt += 1

        # ---- 提交节奏（t_present 间隔；不等于显示缺帧，但换档窗内为硬要求） ----
        top_stall = 0; top_stall_max = 0.0
        for a, b in zip(ts, ts[1:]):
            dtm = (b - a) / 1000.0
            if dtm > THRESH_MS:
                if out_at(pac, (a + b) // 2) >= NEAR_TOP:
                    top_stall += 1
                    if dtm > top_stall_max: top_stall_max = dtm

        # 换档 ±0.3s 窗口：提交 stall + 计数丢失（只算贴顶窗口）
        win_stall = 0; win_lost = 0
        if ev_ts:
            for a, b in zip(ts, ts[1:]):
                dtm = (b - a) / 1000.0
                mid = (a + b) // 2
                if dtm > THRESH_MS and out_at(pac, mid) >= NEAR_TOP and \
                   any(abs(mid - t) <= 300000 for t in ev_ts):
                    win_stall += 1
            for i2 in range(len(cnt_rows)):
                t_end = cnt_rows[i2][0]
                if t_end < t_skip or not any(abs(t_end - t) <= 300000 for t in ev_ts):
                    continue
                j2 = i2
                while j2 > 0 and cnt_rows[j2][0] > t_end - WIN_US:
                    j2 -= 1
                if cnt_rows[j2][0] < t_skip or out_min(pac, cnt_rows[j2][0], t_end) < NEAR_TOP:
                    continue
                lost = (cnt_rows[i2][2] - cnt_rows[j2][2]) - (cnt_rows[i2][1] - cnt_rows[j2][1])
                if lost > win_lost: win_lost = lost

        if bad > 0 or win_stall > 0 or win_lost >= 1 or lost_win_cnt > 0:
            verdict = 'FAIL'
        elif top_stall > 0:
            verdict = 'WARN'
        else:
            verdict = 'PASS'
        print('== %-24s [%s] flips=%d badseq=%d | dPres=%d dRefr=%d ratio=%.4f span=%.1fs | '
              'lost_win_max=%d(%d wins) | submit_stall=%d(max=%.2f) '
              'switch_stall=%d switch_lost=%d | pres_iv p50=%.2f max=%.2f' % (
                  tag, verdict, len(rows), bad, dP, dR, ratio, span_s,
                  lost_win_max, lost_win_cnt, top_stall, top_stall_max,
                  win_stall, win_lost, pct(iv, .5), max(iv) if iv else 0.0))
        if verdict == 'FAIL': rc = 1
    return rc

if __name__ == '__main__':
    sys.exit(main())
