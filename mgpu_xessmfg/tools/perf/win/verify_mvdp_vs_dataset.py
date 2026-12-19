#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Verify MV/DP sampled from consumer (up2/local) against v18 dataset _mv/_depth."""
import argparse, csv, glob, math, mmap, os, struct, sys
from collections import Counter

GW, GH, BS = 32, 18, 8
NC = GW * GH


def half_to_float(h):
    sign = (h >> 15) & 1; exp = (h >> 10) & 0x1F; mant = h & 0x3FF
    if exp == 0:
        v = (mant / 1024.0) * (2.0 ** -14)
    elif exp == 31:
        v = 65504.0
    else:
        v = (1.0 + mant / 1024.0) * (2.0 ** (exp - 15))
    return -v if sign else v


def zscore(v):
    n = float(len(v)); mu = sum(v) / n
    var = sum((x - mu) ** 2 for x in v) / n
    sd = math.sqrt(var) if var > 0 else 1.0
    return [(x - mu) / sd for x in v]


def corr(a, b):
    return sum(x * y for x, y in zip(a, b)) / max(1, len(a))


def dataset_grids(ds_dir):
    mvf = sorted(glob.glob(os.path.join(ds_dir, "f*_mv.raw")))
    dpf = sorted(glob.glob(os.path.join(ds_dir, "f*_depth.raw")))
    if not mvf or len(mvf) != len(dpf):
        raise SystemExit("mv/depth raw mismatch in " + ds_dir)
    mvs, dps = [], []
    for fm, fd in zip(mvf, dpf):
        with open(fm, "rb") as f1, open(fd, "rb") as f2:
            mm1 = mmap.mmap(f1.fileno(), 0, access=mmap.ACCESS_READ)
            mm2 = mmap.mmap(f2.fileno(), 0, access=mmap.ACCESS_READ)
            w, h, fmt, pitch = struct.unpack_from("<IIII", mm1, 0)
            w2, h2, fmt2, pitch2 = struct.unpack_from("<IIII", mm2, 0)
            if (w, h) != (w2, h2) or w < BS or h < BS:
                raise SystemExit("bad header " + fm)
            mv = [0.0] * (2 * NC); dp = [0.0] * NC
            for gy in range(GH):
                cy = int((gy + 0.5) / GH * h)
                if cy + BS > h: cy = h - BS
                for gx in range(GW):
                    cx = int((gx + 0.5) / GW * w)
                    if cx + BS > w: cx = w - BS
                    su = sv = sd = 0.0
                    for y in range(BS):
                        bm = 16 + (cy + y) * pitch + cx * 4
                        bd = 16 + (cy + y) * pitch2 + cx * 4
                        for x in range(BS):
                            hu, hv = struct.unpack_from("<HH", mm1, bm + x * 4)
                            su += half_to_float(hu); sv += half_to_float(hv)
                            sd += struct.unpack_from("<f", mm2, bd + x * 4)[0]
                    idx = gy * GW + gx
                    mv[2 * idx] = su / (BS * BS)
                    mv[2 * idx + 1] = sv / (BS * BS)
                    dp[idx] = sd / (BS * BS)
            mvs.append(mv); dps.append(dp)
            mm1.close(); mm2.close()
    return mvf, mvs, dps


def read_csv(path):
    rows = []
    with open(path, "r", encoding="utf-8", errors="ignore", newline="") as f:
        r = csv.reader(f); next(r, None)
        for row in r:
            if len(row) < 4 + 3 * NC: continue
            try:
                fid = int(float(row[0])); key = int(float(row[1]))
                qpc = int(float(row[2])); out = float(row[3])
                mv = [0.0] * (2 * NC); dp = [0.0] * NC
                for i in range(NC):
                    mv[2 * i] = float(row[4 + 3 * i])
                    mv[2 * i + 1] = float(row[5 + 3 * i])
                    dp[i] = float(row[6 + 3 * i])
            except Exception:
                continue
            rows.append((fid, key, qpc, out, mv, dp))
    return rows

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("dataset_dir")
    ap.add_argument("csv_path")
    ap.add_argument("--max-report", type=int, default=15)
    a = ap.parse_args()
    files, dmv, ddp = dataset_grids(a.dataset_dir)
    wrows = read_csv(a.csv_path)
    print("dataset frames:", len(dmv), "wgc mvdp frames:", len(wrows))
    if not wrows: return 2
    N = len(dmv)
    zmv_d = [zscore(v) for v in dmv]; zdp_d = [zscore(v) for v in ddp]
    wmv = [zscore(r[4]) for r in wrows]; wdp = [zscore(r[5]) for r in wrows]
    direct = []
    for i in range(len(wrows)):
        best = None; second = None
        for j in range(N):
            cm = corr(wmv[i], zmv_d[j]); cd = corr(wdp[i], zdp_d[j])
            sc = 0.5 * (cm + cd)
            if best is None or sc > best[0]:
                second = best; best = (sc, j, cm, cd)
            elif second is None or sc > second[0]:
                second = (sc, j, cm, cd)
        direct.append((best[1], best[0], second[1], second[0],
                       wrows[i][0], wrows[i][1], wrows[i][2], wrows[i][3], best[2], best[3]))
    trans = [None]
    for i in range(1, len(wrows)):
        kk = (wrows[i][0] - wrows[i - 1][0]) % N
        if kk == 0 or kk > N:
            trans.append(None); continue
        dm = [wmv[i][q] - wmv[i - 1][q] for q in range(2 * NC)]
        dd = [wdp[i][q] - wdp[i - 1][q] for q in range(NC)]
        dmn = zscore(dm); ddn = zscore(dd)
        best = None
        for j in range(N):
            jm = [(zmv_d[(j + kk) % N][q] - zmv_d[j][q]) for q in range(2 * NC)]
            jd = [(zdp_d[(j + kk) % N][q] - zdp_d[j][q]) for q in range(NC)]
            sc = 0.5 * (corr(dmn, zscore(jm)) + corr(ddn, zscore(jd)))
            if best is None or sc > best[0]:
                best = (sc, (j + kk) % N, j)
        trans.append(best)
    t_off = Counter(((trans[i][2] - wrows[i - 1][0]) % N) for i in range(1, len(trans)) if trans[i] is not None)
    toff, tcnt = t_off.most_common(1)[0] if t_off else (0, 0)
    d_off = Counter(((d[0] - d[4]) % N) for d in direct)
    doff, dcnt = d_off.most_common(1)[0]
    tmism = []
    for i in range(1, len(trans)):
        if trans[i] is None: continue
        exp_prev = (wrows[i - 1][0] + toff) % N
        if trans[i][2] != exp_prev:
            tmism.append((i, trans[i], exp_prev))
    dmism = [d for d in direct if d[0] != (d[4] + doff) % N]
    print("direct offset_fid=%d (%d/%d)" % (doff, dcnt, len(direct)))
    print("transition offset_fid=%d (%d/%d)" % (toff, tcnt, len(trans) - 1))
    print("direct mismatches: %d / %d" % (len(dmism), len(direct)))
    print("transition mismatches: %d / %d" % (len(tmism), len(trans) - 1))
    mc = [d[8] for d in direct]; dc = [d[9] for d in direct]
    print("direct MV corr min/med/max: %.4f / %.4f / %.4f" % (min(mc), sorted(mc)[len(mc)//2], max(mc)))
    print("direct DP corr min/med/max: %.4f / %.4f / %.4f" % (min(dc), sorted(dc)[len(dc)//2], max(dc)))
    for d in dmism[:a.max_report]:
        print("  DIRECT MISMATCH fid=%u key=%s best_idx=%d sc=%.4f (mv=%.4f dp=%.4f) 2nd=%d %.4f expected=%d" % (
            d[4], d[5], d[0], d[1], d[8], d[9], d[2], d[3], (d[4] + doff) % N))
    for i, t, exp in tmism[:a.max_report]:
        print("  TRANS MISMATCH fid=%u matched_prev=%d sc=%.4f expected_prev=%d" % (
            wrows[i][0], t[2], t[0], exp))
    for d in direct[:3] + direct[-3:]:
        print("  sample fid=%u best_idx=%d sc=%.4f mv=%.4f dp=%.4f" % (d[4], d[0], d[1], d[8], d[9]))
    return 0 if len(tmism) == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
