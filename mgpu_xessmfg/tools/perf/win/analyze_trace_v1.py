#!/usr/bin/env python3
import csv, os, sys, glob, statistics, re
ROOT = "/mnt/e/mgpu_trackb_test/logs/pbz_replay"
def pf(x, d=0.0):
    try: return float(x)
    except Exception: return d
def pct(v, p):
    if not v: return 0.0
    v = sorted(v); return v[min(len(v)-1, max(0, int(round(p*(len(v)-1)))))]
def load(tag):
    d = os.path.join(ROOT, tag)
    p = os.path.join(d, "pacing_trace.csv")
    if not os.path.isfile(p): return None
    rows = []
    for r in csv.DictReader(open(p, newline='')):
        for k in ["t_us","batch_seq","frame_id","k_req","k_applied","in_iv_ms","iv_ema_ms",
                  "out_est","batch_period_ms","prep_ms","submit_ms","exec_ms","exec_seq",
                  "present_ms","fs_present","fs_refresh","vper_batch_us","starve","drainfail",
                  "pairmiss","acq","pll","df_lim_k","k_target","late"]:
            r[k] = pf(r.get(k))
        rows.append(r)
    def read_ev(fn):
        out = []
        fp = os.path.join(d, fn)
        if os.path.isfile(fp):
            for r in csv.DictReader(open(fp, newline='')):
                out.append({"t_us": int(r["t_us"]), "kind": r["kind"],
                            "kv": dict(re.findall(r'(\w+)=([^\s]+)', r["detail"]))})
        return out
    return rows, read_ev("events_consumer.csv"), read_ev("events_producer.csv")

def summarize(tag):
    r = load(tag)
    if not r: print("==", tag, "MISSING"); return
    rows, ev, pev = r
    if not rows: print("==", tag, "EMPTY"); return
    st = [x for x in rows if x["frame_id"] >= 60] or rows
    kmed = int(statistics.median([x["k_applied"] for x in st]))
    c = lambda n: [x[n] for x in st]
    budget = kmed * 1000.0 / 120.0 if kmed else 0.0
    cost90 = pct(c("exec_ms"), .9) + pct([x["prep_ms"]+x["submit_ms"] for x in st], .9)
    outs = []
    for a, b in zip(rows, rows[1:]):
        if b["frame_id"] < 60: continue
        dt = (b["t_us"] - a["t_us"]) / 1e6; dP = b["fs_present"] - a["fs_present"]
        if dt > 0 and dP >= 0: outs.append(dP / dt)
    print("== %-16s rows=%d k=%d in50=%.2f bp50=%.2f out50=%.1f (min %.1f)" % (
        tag, len(rows), kmed, pct(c("in_iv_ms"), .5), pct(c("batch_period_ms"), .5),
        pct(outs, .5), min(outs or [0])))
    print("   exec50/90/max=%.2f/%.2f/%.2f prep+sub90=%.2f present50/90=%.2f/%.2f budget=%.2f slack=%.0f%% vper99/max=%.0f/%.0f" % (
        pct(c("exec_ms"), .5), pct(c("exec_ms"), .9), max(c("exec_ms") or [0]),
        pct([x["prep_ms"]+x["submit_ms"] for x in st], .9),
        pct(c("present_ms"), .5), pct(c("present_ms"), .9), budget,
        100.0*(1-cost90/budget) if budget>0 else 0,
        pct(c("vper_batch_us"), .99), max(c("vper_batch_us") or [0])))
    # transitions
    effs = [e for e in ev if e["kind"] == "k_apply_effective"]
    disps = [e for e in ev if e["kind"] == "k_display_first"]
    ticks = [e for e in pev if e["kind"] == "lim_tick_change"]
    if effs:
        print("   transitions: eff=%d req=%d disp=%d" % (
            len(effs), sum(1 for e in ev if e["kind"]=="k_apply_request"), len(disps)))
        for e in effs[:6]:
            f = int(pf(e["kv"].get("frame")))
            df = next((int(pf(d["kv"].get("frame"))) for d in disps
                       if d["t_us"] >= e["t_us"] and d["kv"].get("k") == e["kv"].get("to")), None)
            tk = [x for x in ticks if x["t_us"] <= e["t_us"] + 200000]
            tick = pf(tk[-1]["kv"].get("new"), 0.0)/1000.0 if tk else 0.0
            settle = None; cnt = 0
            if tick > 0:
                for x in rows:
                    d = x["frame_id"] - f
                    if 0 <= d <= 40:
                        if x["in_iv_ms"] > 1.0 and abs(x["in_iv_ms"] - tick) <= 0.08 * tick:
                            cnt += 1
                            if cnt >= 3: settle = d; break
                        else: cnt = 0
            win = [x for x in rows if f <= x["frame_id"] <= f + 6]
            # display glitches in window: dP != k_applied or dR != k_applied
            gl = 0
            for i in range(1, len(rows)):
                a, b = rows[i-1], rows[i]
                if f <= b["frame_id"] <= f + 6:
                    dP = b["fs_present"] - a["fs_present"]; dR = b["fs_refresh"] - a["fs_refresh"]
                    if int(dP) != int(b["k_applied"]) or int(dR) < int(b["k_applied"]): gl += 1
            print("     eff f=%d %s->%s disp=%s q=%s tick=%.1f settle_batches=%s glitch_rows=%d vpermax=%.0f" % (
                f, e["kv"].get("from"), e["kv"].get("to"), df, (df - f) if df else "?",
                tick, settle, gl, max([x["vper_batch_us"] for x in win] or [0])))
    # F tail per 4s segment
    t0 = rows[0]["t_us"]
    for lo in range(0, 16, 4):
        seg = [x["in_iv_ms"] for x in rows if lo <= (x["t_us"]-t0)/1e6 < lo+4 and x["in_iv_ms"] > 1.0]
        if len(seg) >= 10:
            print("   seg %2d-%2ds n=%d in50=%.1f in90=%.1f F_sup=%.1f F_tail=%.1f" % (
                lo, lo+4, len(seg), pct(seg, .5), pct(seg, .9), 1000.0/pct(seg, .5), 1000.0/pct(seg, .9)))

if __name__ == "__main__":
    tags = sys.argv[1:] or sorted(os.path.basename(x) for x in glob.glob(os.path.join(ROOT, "exp66_V1_*")))
    for t in tags: summarize(t)
