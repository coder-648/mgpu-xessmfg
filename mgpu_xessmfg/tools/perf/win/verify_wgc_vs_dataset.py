#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Verify WGC colour content against the v18 dataset block-luma fingerprint.

Input:
  dataset dir: D:\\mgpu_dataset\\20261219_r10_v18_raw (f*_colour.raw)
  wgc_verify.csv written by mgpu_vrr_host with MGPU_WGC_VERIFY=1
Output:
  For each WGC frame, best matching dataset frame, correlation, and
  consistency of the dataset index sequence (detects stale/mixed content).
"""
import argparse, csv, glob, mmap, os, struct, sys, math
from collections import Counter

GW, GH, BS = 48, 27, 8
NCELL = GW * GH


def zscore(v):
    n = float(len(v))
    mu = sum(v) / n
    var = sum((x - mu) ** 2 for x in v) / n
    sd = math.sqrt(var) if var > 0 else 1.0
    return [(x - mu) / sd for x in v]


def corr(a, b):
    s = 0.0
    for x, y in zip(a, b):
        s += x * y
    return s / max(1, len(a))


def dataset_grids(ds_dir):
    files = sorted(glob.glob(os.path.join(ds_dir, "f*_colour.raw")))
    if not files:
        raise SystemExit("no f*_colour.raw in " + ds_dir)
    grids = []
    for fp in files:
        with open(fp, "rb") as f:
            mm = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
            w, h, fmt, pitch = struct.unpack_from("<IIII", mm, 0)
            if w < BS or h < BS or pitch < w * 4:
                raise SystemExit("bad header " + fp)
            g = [0.0] * NCELL
            for gy in range(GH):
                cy = int((gy + 0.5) / GH * h)
                if cy + BS > h: cy = h - BS
                for gx in range(GW):
                    cx = int((gx + 0.5) / GW * w)
                    if cx + BS > w: cx = w - BS
                    s = 0.0
                    for y in range(BS):
                        base = 16 + (cy + y) * pitch + cx * 4
                        for x in range(BS):
                            v = struct.unpack_from("<I", mm, base + x * 4)[0]
                            r = (v & 0x3FF) / 1023.0
                            gg = ((v >> 10) & 0x3FF) / 1023.0
                            b = ((v >> 20) & 0x3FF) / 1023.0
                            s += max(r, gg, b)
                    g[gy * GW + gx] = s / (BS * BS)
            grids.append(g)
            mm.close()
    return files, grids


def read_wgc_csv(path):
    rows = []
    with open(path, "r", encoding="utf-8", errors="ignore", newline="") as f:
        r = csv.reader(f)
        header = next(r, None)
        for row in r:
            if len(row) < 3 + NCELL:
                continue
            try:
                fid = int(float(row[0]))
                qpc = int(float(row[1]))
                # row[2] = out_hz (only stable out~120 rows are written by host)
                g = [float(x) for x in row[3:3 + NCELL]]
            except Exception:
                continue
            rows.append((fid, qpc, g))
    return rows


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("dataset_dir")
    ap.add_argument("csv_path")
    ap.add_argument("--max-report", type=int, default=30)
    a = ap.parse_args()
    files, dgrids = dataset_grids(a.dataset_dir)
    print("dataset frames:", len(dgrids), "first:", os.path.basename(files[0]),
          "last:", os.path.basename(files[-1]))
    wrows = read_wgc_csv(a.csv_path)
    print("wgc frames:", len(wrows))
    if not wrows:
        return 2
    # pre-normalize
    dz = [zscore(g) for g in dgrids]
    wz = [zscore(x[2]) for x in wrows]
    N = len(dgrids)
    # direct best match
    direct = []
    for i, z in enumerate(wz):
        scores = [corr(z, dz[j]) for j in range(N)]
        order = sorted(range(N), key=lambda j: scores[j], reverse=True)
        direct.append((order[0], scores[order[0]], order[1], scores[order[1]], i,
                       wrows[i][0], wrows[i][1]))
    # transition match: compare consecutive sampled WGC grids separated by fid gap k
    trans = [None]
    for i in range(1, len(wrows)):
        kk = (wrows[i][0] - wrows[i - 1][0]) % N
        if kk == 0 or kk > N:
            trans.append(None)
            continue
        wd = [wz[i][q] - wz[i - 1][q] for q in range(NCELL)]
        wdn = zscore(wd)
        best = None
        for j in range(N):
            dd = [dz[(j + kk) % N][q] - dz[j][q] for q in range(NCELL)]
            c = corr(wdn, zscore(dd))
            if best is None or c > best[0]:
                best = (c, (j + kk) % N, j)
        trans.append(best)
    offs = Counter(((d[0] - d[5]) % N) for d in direct)
    offset, cnt = offs.most_common(1)[0]
    mism = [d for d in direct if d[0] != (d[5] + offset) % N]
    tmism = []
    tn = 0
    for i in range(1, len(trans)):
        if trans[i] is None:
            continue
        tn += 1
        exp_prev = (wrows[i - 1][0] + offset) % N
        if trans[i][2] != exp_prev:
            tmism.append((i, trans[i], exp_prev))
    print("direct best_idx offset_fid=%d (%d/%d frames match)" % (offset, cnt, len(direct)))
    print("direct mismatches: %d / %d" % (len(mism), len(direct)))
    print("transition mismatches: %d / %d" % (len(tmism), tn))
    cors = [d[1] for d in direct]
    print("direct corr min/med/max: %.4f / %.4f / %.4f" % (
        min(cors), sorted(cors)[len(cors) // 2], max(cors)))
    for d in mism[:a.max_report]:
        print("  DIRECT MISMATCH fid=%u qpc=%s: best_idx=%d corr=%.4f (2nd %d %.4f) expected=%d" % (
            d[5], str(d[6]), d[0], d[1], d[2], d[3], (d[5] + offset) % N))
    for i, t, exp in tmism[:a.max_report]:
        print("  TRANS MISMATCH fid=%u: trans_corr=%.4f matched_prev=%d" % (
            wrows[i][0], t[0], t[2]))
    for d in direct[:3] + direct[-3:]:
        print("  sample frame=%d fid=%u best_idx=%d corr=%.4f 2nd=%d %.4f" % (
            d[4], d[5], d[0], d[1], d[2], d[3]))
    return 0 if (len(mism) == 0) else 1


if __name__ == "__main__":
    sys.exit(main())
