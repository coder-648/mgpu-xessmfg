#!/usr/bin/env python3
"""MV 质量离线指标：从 `--dump` 产物测"我们送出去的 MV 对不对"。

为什么需要它：FG 观感问题里最大的一类是"运动矢量与颜色不匹配"（符号反、scale 错、
dilate 过、或者根本不是同一帧）。运行期看不见——所有计数器都正常，只有画面在抖/糊。
本脚本用同一次 dump 里的 colour + MV（+meta 的 mv_scale）做一次**重投影一致性**测量，
把"符号 / 尺度 / 质量"三个问题一次分开。

方法（对每一对相邻帧 i → i+1）：
    delta_px = mv(p) * scale          # XeFG 约定：速度 texel × mv_scale = 像素
    pred(p)  = colour_i(p - delta_px)  （或 p + delta，取决于符号约定）
    err(p)   = |luma(pred) - luma(colour_{i+1})|
报告每种 (符号, 尺度) 假设下的平均绝对误差，最小者即真实约定。

用法：
    python3 dynamic_frame/scripts/metrics_mv_quality.py <dump_dir> [--stride 4] [--json]

判读：
    * 正确约定的 err 应显著低于另一种；符号反了是镜像运动，误差接近随机。
    * 静止/慢速场景（mean_mv 很小）没有分辨力，正常。
    * 四种假设都接近 → MV 与颜色不是同一帧（配对/传输问题），不是符号或尺度问题。
"""
import argparse
import glob
import json
import os
import struct
import sys

def _np():
    """numpy 只在真正做数值时导入：`--check` 可以在没有 numpy 的机器上验证解析层。"""
    try:
        import numpy as np
    except ImportError:
        sys.exit("numpy is required for the numeric pass: pip install numpy "
                 "(or run --check for a parse-only sanity check)")
    return np


def read_meta(dirpath, n):
    path = os.path.join(dirpath, "f%02d_meta.txt" % n)
    if not os.path.isfile(path):
        return None
    meta = {}
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            parts = line.strip().split()
            if parts:
                meta[parts[0]] = parts[1:]
    return meta


def read_raw(path, stride):
    """返回 (array[h, w, ch], fmt)。header = 4 x uint32 {w, h, dxgiFormat, rowPitch}."""
    np = _np()
    with open(path, "rb") as f:
        w, h, fmt, _pitch = struct.unpack("<4I", f.read(16))
    if fmt == 10:        # R16G16B16A16_FLOAT
        dt, ch = np.float16, 4
    elif fmt == 2:       # R32G32B32A32_FLOAT
        dt, ch = np.float32, 4
    elif fmt in (28, 87):  # R8G8B8A8 / B8G8R8A8 UNORM
        dt, ch = np.uint8, 4
    elif fmt == 34:      # R16G16_FLOAT (MV)
        dt, ch = np.float16, 2
    elif fmt == 41:      # R32_FLOAT (depth)
        dt, ch = np.float32, 1
    else:
        raise ValueError("%s: unsupported DXGI_FORMAT %d" % (path, fmt))
    a = np.memmap(path, dtype=dt, mode="r", offset=16, shape=(h, w, ch))
    a = np.asarray(a[::stride, ::stride])
    a = a.astype(np.float32) / (255.0 if dt is np.uint8 else 1.0)
    return a, fmt


def luma(colour):
    np = _np()
    if colour.shape[2] >= 3:
        return 0.25 * colour[:, :, 0] + 0.5 * colour[:, :, 1] + 0.25 * colour[:, :, 2]
    return colour[:, :, 0]


def reproject_error(prev_l, cur_l, mv, scale, sign, stride):
    """前向映射 prev -> cur，返回 (mean_abs_err, coverage, mean_mv_px)。"""
    np = _np()
    h, w = cur_l.shape
    yy, xx = np.mgrid[0:h, 0:w]
    dx = mv[:, :, 0] * scale[0] / stride      # 采样时已经 stride 过，像素步长同比例缩小
    dy = mv[:, :, 1] * scale[1] / stride
    mean_mv = float(np.mean(np.sqrt(dx * dx + dy * dy)))
    sx = np.rint(xx - sign * dx).astype(np.int32)
    sy = np.rint(yy - sign * dy).astype(np.int32)
    ok = (sx >= 0) & (sx < w) & (sy >= 0) & (sy < h)
    if not np.any(ok):
        return None
    pred = np.zeros_like(cur_l)
    pred[ok] = prev_l[sy[ok], sx[ok]]
    err = np.abs(pred[ok] - cur_l[ok])
    return float(np.mean(err)), float(np.mean(ok)), mean_mv


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("dump_dir")
    ap.add_argument("--stride", type=int, default=4, help="spatial subsample (default 4)")
    ap.add_argument("--frames", default="", help="A:B, e.g. 0:20")
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--check", action="store_true",
                    help="parse-only: list frames/headers/meta, no numpy needed")
    args = ap.parse_args()

    frames = sorted(int(os.path.basename(p)[1:3])
                    for p in glob.glob(os.path.join(args.dump_dir, "f*_colour.raw")))
    if len(frames) < 2:
        sys.exit("%s: need at least two dumped frames" % args.dump_dir)

    if args.check:
        print("%-6s %-22s %-18s %s" % ("frame", "colour", "mv", "meta"))
        for n in frames:
            cp = os.path.join(args.dump_dir, "f%02d_colour.raw" % n)
            mp = os.path.join(args.dump_dir, "f%02d_mv.raw" % n)
            try:
                with open(cp, "rb") as f:
                    cw, ch, cf, _ = struct.unpack("<4I", f.read(16))
                cdesc = "%ux%u fmt %u" % (cw, ch, cf)
            except OSError:
                cdesc = "missing"
            try:
                with open(mp, "rb") as f:
                    mw, mh, mf, _ = struct.unpack("<4I", f.read(16))
                mdesc = "%ux%u fmt %u" % (mw, mh, mf)
            except OSError:
                mdesc = "missing"
            meta = read_meta(args.dump_dir, n)
            scale = ""
            if meta and "mv_scale" in meta:
                scale = "mv_scale=%s,%s" % (meta["mv_scale"][0], meta["mv_scale"][1])
            print("%-6d %-22s %-18s %s" % (n, cdesc, mdesc, meta is not None and scale or "missing"))
        print("\ncheck ok: headers readable, %d frames" % len(frames))
        return
    if args.frames:
        a, b = args.frames.split(":")
        lo = int(a) if a else 0
        hi = int(b) if b else 10 ** 9
        frames = [n for n in frames if lo <= n < hi]

    rows = []
    for n_prev, n_cur in zip(frames, frames[1:]):
        cp = os.path.join(args.dump_dir, "f%02d_colour.raw" % n_prev)
        cc = os.path.join(args.dump_dir, "f%02d_colour.raw" % n_cur)
        mp = os.path.join(args.dump_dir, "f%02d_mv.raw" % n_cur)
        meta = read_meta(args.dump_dir, n_cur)
        if not (os.path.isfile(cp) and os.path.isfile(cc) and os.path.isfile(mp)) or meta is None:
            continue
        try:
            colour_p, _ = read_raw(cp, args.stride)
            colour_c, _ = read_raw(cc, args.stride)
            mv, _ = read_raw(mp, args.stride)
        except (ValueError, OSError) as exc:
            print("frame %d: %s" % (n_cur, exc), file=sys.stderr)
            continue
        if mv.shape[2] < 2:
            continue
        # mv_scale 来自 meta：速度 texel × scale = 像素（与 140_frame.inc 的 tag 一致）
        scale_meta = (1.0, 1.0)
        if "mv_scale" in meta and len(meta["mv_scale"]) >= 2:
            scale_meta = (float(meta["mv_scale"][0]), float(meta["mv_scale"][1]))
            if scale_meta == (0.0, 0.0):
                scale_meta = (1.0, 1.0)
        prev_l = luma(colour_p)
        cur_l = luma(colour_c)

        # 2026-11-28（链路审计 #6）：除了 meta（tag 里声明的 mv_scale）与 unit(1,1)，
        # 再加一个 **image** 假设 = (颜色宽, 颜色高)。理由：如果 tag 出去的 MV 网格
        # 与 mv_scale 不一致（例如 MV 被重建到 4K、scale 却还是 1080p），那么"能把
        # MV 与颜色对上"的 scale 会是颜色尺寸而不是 meta 里那个数。
        #   image 胜出  -> tag 的 MV 网格与 mv_scale 不匹配（运动被压缩）
        #   meta 胜出   -> 网格与 scale 一致（现在的配置是对的）
        img_h, img_w = prev_l.shape[0] * args.stride, prev_l.shape[1] * args.stride
        hyps = {}
        for name, scale in (("meta", scale_meta), ("unit", (1.0, 1.0)),
                            ("image", (float(img_w), float(img_h)))):
            for sign in (-1, +1):
                r = reproject_error(prev_l, cur_l, mv, scale, sign, args.stride)
                if r is not None:
                    hyps["%s_%s" % (name, "minus" if sign < 0 else "plus")] = r
        if not hyps:
            continue
        best = min(hyps.items(), key=lambda kv: kv[1][0])
        rows.append({
            "frame": n_cur,
            "best": best[0],
            "best_err": round(best[1][0], 5),
            "coverage": round(best[1][1], 3),
            "mean_mv_px": round(best[1][2], 3),
            "all": {k: round(v[0], 5) for k, v in sorted(hyps.items())},
        })

    if not rows:
        sys.exit("no usable frame pairs (need colour+mv+meta for consecutive frames)")

    if args.json:
        print(json.dumps({"dump": args.dump_dir, "pairs": rows}, indent=1))
        return

    print("%-6s %-12s %8s %8s %9s  %s" %
          ("frame", "best", "err", "cover", "mean_mv", "all hypotheses (mean err)"))
    for r in rows:
        print("%-6d %-12s %8.5f %8.3f %9.3f  %s" %
              (r["frame"], r["best"], r["best_err"], r["coverage"], r["mean_mv_px"],
               " ".join("%s=%.4f" % (k, v) for k, v in r["all"].items())))
    winners = {}
    for r in rows:
        winners[r["best"]] = winners.get(r["best"], 0) + 1
    print("\nwinner: %s" % ", ".join("%s x%d" % (k, v) for k, v in
                                     sorted(winners.items(), key=lambda kv: -kv[1])))
    print("读法：正确约定的 err 应明显低于其它；全都很接近 = MV 与颜色不是同一帧。")
    print("      meta_* 赢 = tag 的 mv_scale 与 MV 网格一致（现在的配置对）；")
    print("      image_* 赢 = tag 的 MV 网格比 mv_scale 大一档（运动被压缩，")
    print("      见 DESIGN_CHAIN_AUDIT §1.2：4K MV 配 1080p scale 的那种情况）。")


if __name__ == "__main__":
    main()
