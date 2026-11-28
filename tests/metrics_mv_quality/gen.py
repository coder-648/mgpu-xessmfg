#!/usr/bin/env python3
"""生成 metrics_mv_quality.py 的合成 dump（不依赖 numpy，纯 struct）。

三个用例：
  mv_ok         : 1280x720? 不需要，64x64 足够；shift=2px，mv_scale=64，mv=2/64
                  -> 正确约定 meta_plus，误差 ~0
  mv_scale_bad  : 同上，但 meta 里写的 scale 是 1（模拟 mv_scale 用错）
                  -> unit_plus 会成为最优，meta_* 明显更差
  mv_sign_flip  : mv 存了相反的符号
                  -> meta_minus 会成为最优

用法：python3 gen.py <out_dir> <case>
"""
import os
import struct
import sys

W = H = 64
SHIFT_PX = 2.0


def write_raw(path, values, channels, dxgi_format, w=None, h=None):
    w = W if w is None else w
    h = H if h is None else h
    with open(path, "wb") as f:
        f.write(struct.pack("<4I", w, h, dxgi_format, w * channels * 2))
        f.write(struct.pack("<%de" % len(values), *values))


def generate(out_dir, case):
    os.makedirs(out_dir, exist_ok=True)
    # 颜色分辨率（MV 网格恒与颜色同尺寸，值恒为 UV）
    cw = ch = W
    shift = SHIFT_PX
    if case == "mv_grid_half":
        # 2026-11-28（链路审计 #6）：颜色 128 宽、真实位移 4 px，而 MV 的 UV 值是按
        # 64 宽那一档算出来的（4/128 == 2/64）。meta 里 scale 写 64 -> meta 假设只
        # 得到 2 px（一半），只有 image(=128) 假设能把两者对上。
        cw = ch = W * 2
        shift = SHIFT_PX * 2
    scale_meta = 64.0
    mv_value = shift / float(cw)                     # 正常：UV 存储
    if case == "mv_scale_bad":
        # 数据已经是"像素"，但 meta 谎报 scale=64 -> meta 假设会算成 64 倍，
        # 只有 unit 假设（scale=1）是对的。这正是 unit_* 这组假设存在的理由。
        mv_value = shift
    elif case == "mv_sign_flip":
        mv_value = -shift / float(cw)                # 存了反号
    elif case not in ("mv_ok", "mv_grid_half"):
        raise SystemExit("unknown case: %s" % case)

    colour_prev, colour_cur, mv = [], [], []
    for y in range(ch):
        for x in range(cw):
            v = x / float(cw)
            colour_prev += [v, v, v, 1.0]
            # frame 1 = frame 0 右移 shift
            w = (x - shift) / float(cw) if x >= shift else 0.0
            colour_cur += [w, w, w, 1.0]
            mv += [mv_value, 0.0]

    write_raw(os.path.join(out_dir, "f00_colour.raw"), colour_prev, 4, 10, cw, ch)
    write_raw(os.path.join(out_dir, "f01_colour.raw"), colour_cur, 4, 10, cw, ch)
    write_raw(os.path.join(out_dir, "f01_mv.raw"), mv, 2, 34, cw, ch)
    with open(os.path.join(out_dir, "f01_meta.txt"), "w", encoding="utf-8") as f:
        f.write("index 1\nmv_scale %.8f %.8f\nrender %d %d\n" % (scale_meta, scale_meta, cw, ch))


if __name__ == "__main__":
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    generate(sys.argv[1], sys.argv[2])
