#!/usr/bin/env python3
"""Generate an fr_codec_bench manifest from a raw dump directory.

Supported dump layout (same as host_dataset_dump_win / offline decode output):
    <dir>/fNNNNNN_colour.raw   (16B header {w,h,fmt,pitch} + pixels)
    <dir>/fNNNNNN_mv.raw
    <dir>/fNNNNNN_depth.raw

The manifest records the 16B-header geometry of every stream, so the bench does not
have to guess formats (colour must be R10G10B10A2_UNORM = fmt 24).

Usage:
    python3 make_codec_manifest.py /mnt/d/mgpu_dataset/20261219_r10_v18_raw frames_r10v18.txt
    python3 make_codec_manifest.py "D:\\mgpu_dataset\\20261219_r10_v18_raw" frames.txt

WSL /mnt/<drive>/ directories are automatically rewritten to <DRIVE>:\\ Windows paths
because fr_codec_bench.exe is a Windows binary.
"""
import argparse
import os
import re
import struct
import sys


def to_win_path(p: str) -> str:
    m = re.match(r"^/mnt/([a-zA-Z])/(.*)$", p)
    if not m:
        return p
    return m.group(1).upper() + ":\\" + m.group(2).replace("/", "\\")


def read_hdr(path: str):
    try:
        with open(path, "rb") as f:
            raw = f.read(16)
    except OSError:
        return None
    if len(raw) < 16:
        return None
    return struct.unpack("<4I", raw)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("dataset_dir")
    ap.add_argument("out", nargs="?", default="frames.txt")
    ap.add_argument("--win-paths", action="store_true",
                    help="always emit Windows paths")
    args = ap.parse_args()

    d = os.path.normpath(args.dataset_dir)
    names = sorted(os.listdir(d))
    frames = []
    for name in names:
        m = re.match(r"^f(\d+)_colour\.raw$", name)
        if not m:
            continue
        n = m.group(1)
        entry = {}
        for stream, tag in (("color", "_colour.raw"), ("mv", "_mv.raw"),
                            ("depth", "_depth.raw")):
            fn = "f" + n + tag
            fp = os.path.join(d, fn)
            if not os.path.isfile(fp):
                entry[stream] = None
                continue
            hdr = read_hdr(fp)
            if hdr is None:
                entry[stream] = None
                continue
            w, h, fmt, pitch = hdr
            emitted = to_win_path(fp) if args.win_paths else to_win_path(fp) if d.startswith("/mnt/") else fp
            entry[stream] = (emitted, fmt, w, h)
        if entry.get("color") is None and entry.get("mv") is None and entry.get("depth") is None:
            continue
        frames.append(entry)

    if not frames:
        print(f"[manifest] no fNNNNNN_colour.raw frames under {d}", file=sys.stderr)
        return 2

    with open(args.out, "w", encoding="utf-8", newline="\n") as f:
        for e in frames:
            parts = []
            for stream, cls in (("color", "color"), ("mv", "mv"), ("depth", "depth")):
                v = e.get(stream)
                if v is None:
                    continue
                p, fmt, w, h = v
                parts.append(f'{cls}="{p}" {cls}_fmt={fmt} {cls}_w={w} {cls}_h={h}')
            f.write("frame " + " ".join(parts) + "\n")
    print(f"[manifest] {len(frames)} frames -> {args.out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
