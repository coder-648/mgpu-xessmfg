#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Sweep WGC lag0 settle values with bench_wgc_stress (content oracle)."""
import argparse, datetime, os, re, subprocess, sys, time

ROOT = os.environ.get("MGPU_TEST_ROOT", r"E:\mgpu_trackb_test")
EXE = os.path.join(ROOT, "bin", "mgpu_wgc_stress.exe")


def run_one(mode, val, seconds, width, height, fps):
    env = os.environ.copy()
    if mode == "lag1":
        env["MGPU_WGC_LAGMARK"] = "1"
        env.pop("MGPU_WGC_SETTLE_MS", None)
    else:
        env["MGPU_WGC_LAGMARK"] = "0"
        if val is None:
            env.pop("MGPU_WGC_SETTLE_MS", None)
        else:
            env["MGPU_WGC_SETTLE_MS"] = str(val)
    cmd = [EXE, "--seconds", str(seconds), "--width", str(width),
           "--height", str(height), "--fps", str(fps)]
    t0 = time.time()
    p = subprocess.run(cmd, env=env, stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT, text=True, errors="ignore",
                       timeout=seconds + 20)
    out = p.stdout or ""
    res = None
    for ln in out.splitlines():
        if "[stress] RESULT" in ln:
            res = ln.strip()
    row = {"mode": mode, "settle": "default" if val is None else str(val),
           "rc": p.returncode, "elapsed": round(time.time() - t0, 1),
           "result": res or out.strip()[-300:]}
    if res:
        for k in ("frames", "clean", "mixed", "corrupt", "drop",
                  "mixed_pct", "cap_p50_us", "cap_p99_us"):
            m = re.search(k + r"=([0-9.]+)", res)
            if m:
                row[k] = m.group(1)
    return row, out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--seconds", type=int, default=8)
    ap.add_argument("--width", type=int, default=1920)
    ap.add_argument("--height", type=int, default=1080)
    ap.add_argument("--fps", type=int, default=30)
    ap.add_argument("--values", default="0,2,4,6,8,10,12,default")
    ap.add_argument("--modes", default="lag0,lag1")
    a = ap.parse_args()
    if not os.path.exists(EXE):
        print("[stress] FAIL missing exe: %s" % EXE)
        return 2
    values = [None if v == "default" else int(v) for v in a.values.split(",") if v != ""]
    modes = [m.strip() for m in a.modes.split(",") if m.strip()]
    rows = []
    for mode in modes:
        vals = [None] if mode == "lag1" else values
        for v in vals:
            row, out = run_one(mode, v, a.seconds, a.width, a.height, a.fps)
            rows.append(row)
            print("[stress] mode=%-4s settle=%-7s frames=%-5s mixed=%-5s "
                  "mixed_pct=%-7s cap_p50=%-7s p99=%-7s rc=%s" %
                  (row["mode"], row["settle"], row.get("frames", "?"),
                   row.get("mixed", "?"), row.get("mixed_pct", "?"),
                   row.get("cap_p50_us", "?"), row.get("cap_p99_us", "?"),
                   row["rc"]))
            sys.stdout.flush()
    stamp = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
    outdir = os.path.join(ROOT, "logs")
    os.makedirs(outdir, exist_ok=True)
    csv = os.path.join(outdir, "wgc_stress_%s.csv" % stamp)
    with open(csv, "w", encoding="utf-8") as f:
        keys = ["mode", "settle", "frames", "clean", "mixed", "corrupt", "drop",
                "mixed_pct", "cap_p50_us", "cap_p99_us", "rc", "elapsed"]
        f.write(",".join(keys) + "\n")
        for r in rows:
            f.write(",".join(str(r.get(k, "")) for k in keys) + "\n")
    print("[stress] csv=%s" % csv)
    return 0


if __name__ == "__main__":
    sys.exit(main())
