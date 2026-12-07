#!/usr/bin/env python3
# ============================================================================
#  mgpu_xessmfg / tools / metrics / analyze.py
#
#  解析 consumer/producer 的 JSONL 遥测（§10.4 schema），输出量化报告：
#    · 帧数/丢弃/覆盖/空槽、tag 成功/失败、XeFG 呈现与结果码
#    · acc_p50 与 tick 的偏差（验收 acc_p50≈tick）
#    · copy_wait p50/p95、pair、GPU busy/period、能力区间
#    · 事件统计（session_reset / tag_fail / drop_oldest / overrun …）
#
#  用法：python3 analyze.py mgpu_consumer_metrics.jsonl [more.jsonl ...]
# ============================================================================
import sys, json, statistics as st

def load(paths):
    rows = []
    for p in paths:
        try:
            with open(p, "r", encoding="utf-8", errors="replace") as f:
                for ln in f:
                    ln = ln.strip()
                    if not ln:
                        continue
                    try:
                        rows.append(json.loads(ln))
                    except Exception:
                        pass
        except FileNotFoundError:
            print(f"[warn] not found: {p}")
    return rows

def col(rows, key, default=0):
    return [r.get(key, default) for r in rows]

def pct(xs, p):
    xs = sorted(x for x in xs if x is not None)
    if not xs:
        return 0
    k = max(0, min(len(xs) - 1, int(round((p / 100.0) * (len(xs) - 1)))))
    return xs[k]

def main():
    if len(sys.argv) < 2:
        print("usage: analyze.py <metrics.jsonl> [...]"); return 2
    rows = load(sys.argv[1:])
    if not rows:
        print("no rows"); return 1

    n = len(rows)
    def last(key): return rows[-1].get(key, 0)
    def summ(key):
        xs = [r.get(key, 0) or 0 for r in rows]
        return sum(xs), max(xs) if xs else 0

    acc = [r.get("acc_p50_us", 0) or 0 for r in rows]
    tick = [r.get("tick_us", 0) or 0 for r in rows]
    acc_t = [a for a, t in zip(acc, tick) if t > 0]
    tick_t = [t for t in tick if t > 0]
    err = [abs(a - t) / t for a, t in zip(acc, tick) if t > 0]
    acc_err = (st.mean(err) * 100.0) if err else 0.0

    tag_fail_sum, tag_fail_max = summ("tag_fail")
    drop_sum, drop_max = summ("drops")
    over_sum, over_max = summ("overruns")
    ev_sum, ev_max = summ("events")

    print("=== mgpu_xessmfg metrics report ===")
    print(f"rows               : {n}")
    print(f"frames_present(last): {last('frames_present')}")
    print(f"frames_cons(last)  : {last('frames_cons')}")
    print(f"xefg_presented(last): {last('xefg_frames_presented')}  result={last('xefg_result')}")
    print(f"tag_fail sum/max   : {tag_fail_sum}/{tag_fail_max}")
    print(f"drops sum/max      : {drop_sum}/{drop_max}")
    print(f"overrun sum/max    : {over_sum}/{over_max}")
    print(f"copy_wait p50/p95  : {pct(col(rows,'copy_wait_p50_us'),50)}/{pct(col(rows,'copy_wait_p95_us'),95)} us")
    print(f"pair_exact p50     : {pct(col(rows,'pair_exact_pct'),50)} %")
    print(f"gpu busy/period p50: {pct(col(rows,'gpu_busy_p50_us'),50)}/{pct(col(rows,'gpu_period_p50_us'),50)} us")
    print(f"cap lo/hi (last)   : {last('capability_lo_hz')}/{last('capability_hi_hz')} Hz")
    print(f"pace_state/k/refresh(last): {last('pace_state')}/{last('k')}/{last('refresh_hz')}")
    if tick_t:
        print(f"tick_p50           : {pct(tick_t,50)} us   acc_err(mean): {acc_err:.1f}%")
    print(f"events rows sum    : {ev_sum} (max/row {ev_max})")

    # ---- P5：新增口径（acc p90-p50 / out_hz / 丢弃细分 / pair 细分）--------
    def pair_pct(key):
        e = last("pair_exact")
        x = last(key)
        tot = e + x + last("pair_noslot") + last("pair_dup") + last("pair_ambig")
        return (100.0 * e / tot) if tot else 0.0
    acc90 = [r.get("acc_p90_us", 0) or 0 for r in rows]
    p50 = pct([a for a in acc if a], 50)
    p90 = pct(acc90, 90)
    if p50 and p90:
        print(f"acc p50/p90        : {p50}/{p90} us  (p90-p50={p90-p50} us)")
    out = [r.get("out_hz", 0) or 0 for r in rows]
    if any(out):
        print(f"out_hz p50         : {pct(out,50)} Hz")
    print(f"drops detail(last) : drop_oldest={last('drop_oldest')} skip_empty={last('skip_empty')} reuse={last('reuse_hold')}")
    print(f"pair exact/noslot/dup/ambig(last): "
          f"{last('pair_exact')}/{last('pair_noslot')}/{last('pair_dup')}/{last('pair_ambig')} "
          f"(exact {pair_pct('pair_noslot'):.1f}%)")

    # 验收提示
    verdict = []
    if tick_t and acc_err < 15:
        verdict.append("acc_p50≈tick: OK")
    elif tick_t:
        verdict.append("acc_p50≈tick: WARN")
    if drop_sum == 0:
        verdict.append("K_drop_oldest≈0: OK")
    else:
        verdict.append("K_drop_oldest≈0: WARN")
    if tag_fail_sum == 0:
        verdict.append("tag_fail=0: OK")
    if p50 and p90 and (p90 - p50) <= 100:
        verdict.append("acc p90-p50<=100us: OK")
    elif p50 and p90:
        verdict.append("acc p90-p50<=100us: WARN")
    print("verdict: " + "; ".join(verdict) if verdict else "verdict: (no pace data)")
    return 0

if __name__ == "__main__":
    sys.exit(main())
