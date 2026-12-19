#!/usr/bin/env python3
# ============================================================================
#  mgpu_xessmfg / scripts / make_xefg_manifest.py
#
#  把一份"dump 目录"转成 `mgpu_xefg_bench` 能吃的 manifest（frames.txt）。
#  用法：
#     python3 make_xefg_manifest.py E:\mgpu_dataset --out frames.txt
#     python3 make_xefg_manifest.py E:\mgpu_dataset --out frames.txt ^
#         --color-w 3840 --color-h 2160 --color-fmt r10 --mv-fmt rg16f --depth-fmt d32
#
#  识别规则（文件名小写后包含即可）：
#     hudless: hud / hudless
#     color  : color / colour / col / bb / backbuffer / present
#     mv     : mv / motion / velocity / vec
#     depth  : depth / dep / d32
#  帧号：文件名里**最后一段数字**（`f000012_*` / `*_0012.raw` 都行）。
#  尺寸/格式：① 同名 meta（.json/.txt/.meta）里的 width/height/format；
#             ② 命令行 --*-w/h/fmt 覆盖；③ 都没有就跳过该帧（不猜）。
# ============================================================================
import argparse
import json
import os
import re
import sys

FMT_BPP = {"r10": 4, "rgba8": 4, "bgra8": 4, "rgba16f": 8,
           "rg16f": 4, "rg16": 4, "d32": 4, "r32f": 4, "d24s8": 4}


def classify(name: str):
    low = name.lower()
    if "hud" in low:
        return "hudless"
    if any(p in low for p in ("color", "colour", "backbuffer", "present")) or \
       low.startswith("bb") or "_bb" in low or "col_" in low:
        return "color"
    if any(p in low for p in ("motion", "velocity", "vec")) or \
       low.startswith("mv") or "_mv" in low or "mv_" in low:
        return "mv"
    if "depth" in low or low.startswith("dep") or "_dep" in low or "d32" in low:
        return "depth"
    return None


def frame_key(name: str):
    nums = re.findall(r"\d+", os.path.basename(name))
    return nums[-1].zfill(6) if nums else None


def read_sidecar(path: str):
    """同名的 meta 里尽力抓 width/height/format（json 或 key=value）。"""
    out = {}
    base = os.path.splitext(path)[0]
    for cand in (base + ".json", base + ".txt", base + ".meta"):
        if not os.path.isfile(cand):
            continue
        try:
            with open(cand, "r", encoding="utf-8", errors="replace") as f:
                text = f.read()
        except OSError:
            continue
        try:
            obj = json.loads(text)
            if isinstance(obj, dict):
                for k, v in obj.items():
                    if isinstance(v, (int, str)):
                        out.setdefault(str(k).lower(), v)
        except (json.JSONDecodeError, ValueError):
            for line in text.splitlines():
                m = re.match(r"\s*([A-Za-z_]+)\s*[=:]\s*(\S+)", line)
                if m:
                    out.setdefault(m.group(1).lower(), m.group(2))
        break
    return out


def read_frame_meta(dirname, num):
    """读 `fNN_meta.txt`（lock_frame dump 的格式）：
         jitter a b / mv_scale a b / colour WxH fmt N / mv WxH fmt N / depth WxH fmt N
    """
    out = {}
    try:
        names = os.listdir(dirname)
    except OSError:
        return out
    tag = "f%s_" % num
    for fn in names:
        low = fn.lower()
        if "meta" not in low or tag not in low:
            continue
        path = os.path.join(dirname, fn)
        try:
            with open(path, "r", encoding="utf-8", errors="replace") as fh:
                text = fh.read()
        except OSError:
            continue
        for line in text.splitlines():
            parts = line.split()
            if not parts:
                continue
            k = parts[0].lower()
            if k in ("colour", "color"):
                k = "color"
            if k in ("color", "mv", "depth") and len(parts) >= 2 and "x" in parts[1]:
                try:
                    w, h = parts[1].lower().split("x")[:2]
                    out.setdefault(k + "_w", int(w))
                    out.setdefault(k + "_h", int(h))
                except ValueError:
                    pass
            elif k in ("jitter", "mv_scale") and len(parts) >= 3:
                out[k] = parts[1] + "," + parts[2]
        break
    return out


def winify(p: str) -> str:
    """把 WSL 的 /mnt/e/... 转成 Windows 的 E:\\...（bench 是 Windows exe）。"""
    m = re.match(r"^/mnt/([A-Za-z])/(.*)$", p)
    if m:
        return "%s:\\%s" % (m.group(1).upper(), m.group(2).replace("/", "\\"))
    return p


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("root")
    ap.add_argument("--out", default="frames.txt")
    ap.add_argument("--color-fmt", default="r10")
    ap.add_argument("--mv-fmt", default="rg16f")
    ap.add_argument("--depth-fmt", default="d32")
    ap.add_argument("--hudless-fmt", default="r10")
    ap.add_argument("--color-w", type=int, default=0)
    ap.add_argument("--color-h", type=int, default=0)
    ap.add_argument("--mv-w", type=int, default=0)
    ap.add_argument("--mv-h", type=int, default=0)
    ap.add_argument("--depth-w", type=int, default=0)
    ap.add_argument("--depth-h", type=int, default=0)
    ap.add_argument("--limit", type=int, default=0, help="只取前 N 帧")
    ap.add_argument("--win-paths", action="store_true", help="输出 E:/... 转成 Windows 形式（Windows exe 用）")
    args = ap.parse_args()

    conv = winify if args.win_paths else (lambda x: x)
    frames = {}
    for dirpath, _dirs, files in os.walk(args.root):
        for fn in files:
            low = fn.lower()
            if not low.endswith((".raw", ".bin")):
                continue
            kind = classify(fn)
            key = frame_key(fn)
            if kind is None or key is None:
                continue
            frames.setdefault(key, {})[kind] = os.path.join(dirpath, fn)
            frames[key]["__num"] = re.findall(r"\d+", fn)[-1]

    keys = sorted(frames.keys())
    if args.limit > 0:
        keys = keys[: args.limit]
    if not keys:
        print("没有可识别的 .raw/.bin（文件名需带 color/mv/depth/hud），或没有帧号",
              file=sys.stderr)
        return 2

    lines = ["# mgpu_xefg_bench manifest (generated) — 见 docs/rewrite/49_XEFG_BENCH.md"]
    skipped = 0
    last = {}          # 同一份 dump 里尺寸通常不变：缺 meta 的帧沿用上一帧
    for key in keys:
        f = frames[key]
        if "color" not in f or "mv" not in f or "depth" not in f:
            skipped += 1
            continue
        meta = dict(last)
        meta.update(read_sidecar(f["color"]))
        meta.update(read_frame_meta(os.path.dirname(f["color"]), f.get("__num", "")))
        try:
            cw = args.color_w or int(meta.get("color_w", meta.get("width", 0)) or 0)
            ch = args.color_h or int(meta.get("color_h", meta.get("height", 0)) or 0)
            mw = args.mv_w or int(meta.get("mv_w", 0) or 0) or cw
            mh = args.mv_h or int(meta.get("mv_h", 0) or 0) or ch
            dw = args.depth_w or int(meta.get("depth_w", 0) or 0) or cw
            dh = args.depth_h or int(meta.get("depth_h", 0) or 0) or ch
        except (TypeError, ValueError):
            skipped += 1
            continue
        if cw <= 0 or ch <= 0:
            skipped += 1
            continue
        last = {"color_w": cw, "color_h": ch, "mv_w": mw, "mv_h": mh,
                "depth_w": dw, "depth_h": dh}
        parts = [
            "frame",
            'color="%s"' % conv(f["color"]), "color_fmt=%s" % args.color_fmt,
            "color_w=%d" % cw, "color_h=%d" % ch,
            'mv="%s"' % conv(f["mv"]), "mv_fmt=%s" % args.mv_fmt,
            "mv_w=%d" % mw, "mv_h=%d" % mh,
            'depth="%s"' % conv(f["depth"]), "depth_fmt=%s" % args.depth_fmt,
            "depth_w=%d" % dw, "depth_h=%d" % dh,
        ]
        if meta.get("jitter"):
            parts.append("jitter=%s" % meta["jitter"])
        if meta.get("mv_scale"):
            parts.append("mvscale=%s" % meta["mv_scale"])
        if "hudless" in f:
            parts += ['hudless="%s"' % conv(f["hudless"]),
                      "hudless_fmt=%s" % args.hudless_fmt]
        lines.append(" ".join(parts))

    with open(args.out, "w", encoding="utf-8", newline="\n") as fp:
        fp.write("\n".join(lines) + "\n")
    print("frames=%d skipped=%d -> %s" % (len(lines) - 1, skipped, args.out))
    if len(lines) - 1 == 0:
        print("提示：用 --color-w/--color-h 指定尺寸（或提供带 width/height 的 meta）",
              file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
