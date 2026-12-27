#!/usr/bin/env python3
# -*- coding: ascii -*-
"""Offline dataset validator for mgpu_xessmfg consumer dump (MGPU_DUMP_DATASET).

Usage:
  python check_dataset.py <dataset_dir> [--frames N] [--samples K]
Checks:
  - per-frame files fNNNNNN_{colour,mv,depth}.raw + frame.bin + meta.txt
  - frame number continuity / duplicates / missing
  - 16B headers {w,h,fmt,pitch} and file sizes
  - sequence keys in meta.txt (mv/dp/pres == seq)
  - colour/depth non-empty; MV NON-ZERO (0 = FAIL), finite, basic stats
  - sl_raw lines present (optional info)
Exit code 0 = PASS, 1 = FAIL.
"""
import os, re, sys, math, struct, argparse

EXPECT = {
    'colour.raw': None,   # any width/height; fmt printed
    'mv.raw': 34,         # R16G16_FLOAT (pixel-space velocity)
    'depth.raw': 41,      # R32_FLOAT
}

def parse_hdr(path):
    with open(path, 'rb') as f:
        b = f.read(16)
    if len(b) != 16:
        return None
    w, h, fmt, pitch = struct.unpack('<4I', b)
    return w, h, fmt, pitch

def sample_mv(path, w, h, pitch, grid=32):
    nz = 0; cnt = 0; mx = 0.0; my = 0.0; bad = 0
    row_bytes = w * 4
    with open(path, 'rb') as f:
        f.seek(16)
        for y in range(0, h, grid):
            f.seek(16 + y * pitch)
            row = f.read(row_bytes)
            if len(row) < row_bytes:
                bad += 1; continue
            for x in range(0, w, grid):
                vx, vy = struct.unpack_from('<ee', row, x * 4)
                cnt += 1
                if not (math.isfinite(vx) and math.isfinite(vy)):
                    bad += 1; continue
                if vx != 0.0 or vy != 0.0:
                    nz += 1
                ax = abs(vx); ay = abs(vy)
                if ax > mx: mx = ax
                if ay > my: my = ay
    return nz, cnt, mx, my, bad

def sample_depth(path, w, h, pitch, grid=32):
    vals = []; bad = 0
    row_bytes = w * 4
    with open(path, 'rb') as f:
        for y in range(0, h, grid):
            f.seek(16 + y * pitch)
            row = f.read(row_bytes)
            if len(row) < row_bytes:
                bad += 1; continue
            for x in range(0, w, grid):
                v = struct.unpack_from('<f', row, x * 4)[0]
                if math.isfinite(v): vals.append(v)
                else: bad += 1
    return vals, bad

def sample_colour(path, w, h, pitch, grid=32):
    nz = 0; cnt = 0; sumv = 0.0; mn = 1e9; mx = -1.0
    row_bytes = w * 4
    with open(path, 'rb') as f:
        for y in range(0, h, grid):
            f.seek(16 + y * pitch)
            row = f.read(row_bytes)
            if len(row) < row_bytes: continue
            for x in range(0, w, grid):
                v = struct.unpack_from('<I', row, x * 4)[0]
                r = v & 1023; g = (v >> 10) & 1023; b = (v >> 20) & 1023
                lu = (r + g + b) / 3.0
                if v != 0: nz += 1
                cnt += 1; sumv += lu
                if lu < mn: mn = lu
                if lu > mx: mx = lu
    return nz, cnt, (sumv / cnt if cnt else 0.0), mn, mx

def parse_meta(path):
    out = {}
    sl = {}
    try:
        txt = open(path, 'r', errors='ignore').read().splitlines()
    except OSError:
        return out, sl
    for line in txt:
        line = line.strip()
        if not line: continue
        if line.startswith('sl_raw'):
            parts = line.split()
            sl[parts[0]] = line
            for kv in parts[1:]:
                if '=' in kv:
                    k, v = kv.split('=', 1); sl[k] = v
            continue
        parts = line.split()
        if len(parts) >= 2 and parts[0] in ('id', 'seq', 'colour', 'keys', 'codec', 'slot_bytes', 'mv', 'depth'):
            out[parts[0]] = ' '.join(parts[1:])
    return out, sl

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('dataset')
    ap.add_argument('--frames', type=int, default=0, help='expected frame count (0=any)')
    ap.add_argument('--samples', type=int, default=3, help='number of frames for content sampling')
    ap.add_argument('--allow-zero-mv', action='store_true', help='do not fail on all-zero MV')
    a = ap.parse_args()
    D = a.dataset
    if not os.path.isdir(D):
        print('FAIL: dataset dir not found:', D); return 1
    files = os.listdir(D)
    seqs = sorted(int(m.group(1)) for f in files
                  for m in [re.match(r'f(\d+)_colour\.raw$', f)] if m)
    errors = []; warns = []
    print('dataset:', D)
    if not seqs:
        print('FAIL: no fNNNNNN_colour.raw files'); return 1
    diffs = sorted(set(b - a2 for a2, b in zip(seqs, seqs[1:])))
    missing = [x for x in range(seqs[0], seqs[-1] + 1) if x not in set(seqs)]
    print('frames=%d range=%d..%d diffs=%s missing=%d' % (len(seqs), seqs[0], seqs[-1], diffs, len(missing)))
    if diffs != [1] or missing:
        errors.append('frame numbers not continuous (diffs=%s missing=%d)' % (diffs, len(missing)))
    if a.frames and len(seqs) != a.frames:
        warns.append('expected %d frames, got %d' % (a.frames, len(seqs)))
    # counts + headers/sizes for every frame
    hdr_info = {}
    for suf in ('colour.raw', 'mv.raw', 'depth.raw'):
        have = [f for f in files if f.endswith('_' + suf)]
        if len(have) != len(seqs):
            errors.append('%s count %d != colour %d' % (suf, len(have), len(seqs)))
        hdr = parse_hdr(os.path.join(D, 'f%06d_%s' % (seqs[0], suf)))
        if hdr is None:
            errors.append('%s bad header' % suf); continue
        w, h, fmt, pitch = hdr
        hdr_info[suf] = hdr
        print('%-12s hdr: %dx%d fmt=%d pitch=%d' % (suf, w, h, fmt, pitch))
        if pitch < w * 4: errors.append('%s pitch %d < w*4 %d' % (suf, pitch, w * 4))
        if EXPECT.get(suf) is not None and fmt != EXPECT[suf]:
            errors.append('%s fmt=%d != expected %d' % (suf, fmt, EXPECT[suf]))
        sz = os.path.getsize(os.path.join(D, 'f%06d_%s' % (seqs[0], suf)))
        if sz != 16 + pitch * h:
            errors.append('%s size %d != 16+pitch*h %d' % (suf, sz, 16 + pitch * h))
    for suf in ('frame.bin', 'meta.txt'):
        have = [f for f in files if f.endswith('_' + suf)]
        if len(have) != len(seqs):
            errors.append('%s count %d != colour %d' % (suf, len(have), len(seqs)))
    # meta sanity on first + last frame
    for s in (seqs[0], seqs[-1]):
        m, sl = parse_meta(os.path.join(D, 'f%06d_meta.txt' % s))
        if not m:
            errors.append('meta missing/unreadable f%06d' % s); continue
        keys = m.get('keys', '')
        if ('mv=%d' % s) not in keys or ('dp=%d' % s) not in keys:
            errors.append('f%06d meta keys mismatch: %s' % (s, keys))
        print('meta f%06d: colour=%s keys=%s' % (s, m.get('colour', '?'), keys))
        if sl:
            print('  sl_raw: valid=%s engine=%s tagmask=%s structVer=%s' %
                  (sl.get('valid','?'), sl.get('engine','?'), sl.get('tagmask','?'), sl.get('structVer','?')))
    # content samples
    picks = sorted(set([seqs[0], seqs[len(seqs)//2], seqs[-1]]) if a.samples >= 3 else seqs[:max(1, a.samples)])
    for s in picks:
        base = os.path.join(D, 'f%06d_' % s)
        w, h, fmt, pitch = hdr_info['mv.raw']
        nz, cnt, mx, my, bad = sample_mv(base + 'mv.raw', w, h, pitch)
        ratio = (100.0 * nz / cnt) if cnt else 0.0
        print('mv f%06d: nonzero=%.2f%% max|x|=%.3f max|y|=%.3f bad=%d' % (s, ratio, mx, my, bad))
        if cnt == 0 or nz == 0:
            if a.allow_zero_mv: warns.append('f%06d MV all zero' % s)
            else: errors.append('f%06d MV all zero (raw mv.raw)' % s)
        elif ratio < 50.0:
            warns.append('f%06d MV nonzero only %.1f%%' % (s, ratio))
        dw, dh, dfmt, dpitch = hdr_info['depth.raw']
        dv, dbad = sample_depth(base + 'depth.raw', dw, dh, dpitch)
        if not dv:
            errors.append('f%06d depth empty' % s)
        else:
            print('depth f%06d: min=%.6f max=%.6f mean=%.6f bad=%d' %
                  (s, min(dv), max(dv), sum(dv)/len(dv), dbad))
            if max(dv) == min(dv): warns.append('f%06d depth constant' % s)
        cw, ch, cfmt, cpitch = hdr_info['colour.raw']
        cnz, ccnt, cmean, cmn, cmx = sample_colour(base + 'colour.raw', cw, ch, cpitch)
        print('colour f%06d: nonzero=%.1f%% mean=%.1f min=%.1f max=%.1f' %
              (s, 100.0*cnz/max(1,ccnt), cmean, cmn, cmx))
        if cmx <= cmn:
            errors.append('f%06d colour constant' % s)
    for wmsg in warns: print('WARN:', wmsg)
    if errors:
        for e in errors: print('FAIL:', e)
        print('RESULT: FAIL (%d errors, %d warns)' % (len(errors), len(warns)))
        return 1
    print('RESULT: PASS (%d frames, %d warns)' % (len(seqs), len(warns)))
    return 0

if __name__ == '__main__':
    sys.exit(main())
