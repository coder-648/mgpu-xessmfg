#!/usr/bin/env python3
# ============================================================================
#  scripts/xefg_capacity.py  —— XeFG 容量规划表（显卡 × 分辨率 × 档位 × MV/depth 尺寸）
#
#  做什么：对每个 (k, pct) 组合，用 bench/mgpu_xefg_bench.exe 测一次 Execute 的
#           GPU p50，然后按"目标输出帧率"算占用率与可行性，输出 markdown + CSV。
#
#  口径（重要，见 51_BACKPRESSURE_3STATE_CAP.md §7.36/7.37）：
#    · k=2 用库默认（keep2x）；k>2 必须加 `--mfg-port`（真多帧模型）。
#    · MV/depth 尺寸 = colour 尺寸 × pct（真实管线里 MV/dp 远小于 colour：
#      colour 3840×2160、MV/dp 1267×712 ⇒ pct≈33）。
#    · 批预算 = k / 目标输出帧率（一次 Execute 必须在这个窗口内完成）。
#    · FG 占用 = p50 / 预算；可支撑输入 = 1000 / p50；理论上限输出 = k × 可支撑输入。
#
#  用法：
#    python3 scripts/xefg_capacity.py                       # 默认 GPU0, 4K, 120Hz, k=2,3,4, pct=100,66,50,33,22
#    python3 scripts/xefg_capacity.py --gpu 0 --out-hz 120 --ks 2,3,4 --pcts 33,50
#    python3 scripts/xefg_capacity.py --secs 10 --warmup 30 --csv logs/cap.csv
# ============================================================================
import argparse
import os
import re
import subprocess
import sys

BENCH = r"E:\mgpu_trackb_test\bench\mgpu_xefg_bench.exe"
SEG   = r"E:\mgpu_dataset\20261121_155534_full\seg-full"
MANI  = "m4k.txt"          # 与 raw 同目录、相对文件名（bench 的 ParseFmt 只认名字）

RE_P50 = re.compile(r"gpu p50=([0-9.]+) p95=([0-9.]+) max=([0-9.]+)")
RE_PCT = re.compile(r"pct=\s*(\d+) mv=(\d+)x(\d+)")


def run_case(k, pct, secs, warmup, gpu):
    cmd = [BENCH, "--manifest", MANI, "--k", str(k), "--frames", "8",
           "--warmup", str(warmup), "--seconds", str(secs),
           "--adapter", str(gpu), "--sizes", str(pct)]
    if k > 2:
        cmd.append("--mfg-port")
    line = subprocess.list2cmdline(cmd)
    full = f"cd /d {SEG} && {line}"
    try:
        pr = subprocess.run(["cmd.exe", "/c", full], capture_output=True,
                            timeout=secs + warmup * 0.05 + 120)
        out = (pr.stdout or b"").decode("gbk", errors="replace") + \
              (pr.stderr or b"").decode("gbk", errors="replace")
    except Exception as e:                                    # noqa: BLE001
        return None, str(e)
    m = RE_P50.search(out)
    if not m:
        return None, "no gpu p50 in output"
    p50, p95, pmax = (float(m.group(1)), float(m.group(2)), float(m.group(3)))
    mp = RE_PCT.search(out)
    mv = f"{mp.group(2)}x{mp.group(3)}" if mp else "?"
    return {"k": k, "pct": pct, "mv": mv, "p50": p50, "p95": p95, "max": pmax}, None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--gpu", type=int, default=0, help="DXGI adapter index (0=6750 GRE, 1=3080 Ti)")
    ap.add_argument("--out-hz", type=float, default=120.0, help="目标输出帧率（面板 C）")
    ap.add_argument("--ks", default="2,3,4")
    ap.add_argument("--pcts", default="100,66,50,33,22", help="MV/depth 相对 colour 的线性比例")
    ap.add_argument("--secs", type=int, default=10)
    ap.add_argument("--warmup", type=int, default=30, help="预热帧数（必须，见 §7.36）")
    ap.add_argument("--csv", default="")
    a = ap.parse_args()

    ks = [int(x) for x in a.ks.split(",") if x.strip()]
    pcts = [int(x) for x in a.pcts.split(",") if x.strip()]
    C = a.out_hz

    rows = []
    print(f"[cap] gpu={a.gpu} out={C:.0f}Hz warmup={a.warmup} secs={a.secs} "
          f"ks={ks} pcts={pcts}", flush=True)
    for k in ks:
        for pct in pcts:
            sys.stdout.write(f"[cap] k={k} pct={pct:>3} ... ")
            sys.stdout.flush()
            r, err = run_case(k, pct, a.secs, a.warmup, a.gpu)
            if r is None:
                print(f"FAIL ({err})")
                continue
            budget = C and (1000.0 * k / C) or 0.0        # 一次 Execute 的预算 ms
            use = (r["p50"] / budget) if budget > 0 else 0.0
            max_in = 1000.0 / r["p50"] if r["p50"] > 0 else 0.0
            max_out = k * max_in
            verdict = "OK" if use <= 0.85 else ("EDGE" if use <= 1.0 else "NO")
            r.update(budget=budget, use=use, max_in=max_in, max_out=max_out, verdict=verdict)
            rows.append(r)
            print(f"p50={r['p50']:6.2f}ms use={use*100:5.1f}% {verdict}", flush=True)

    if not rows:
        print("[cap] no data")
        return 1

    print()
    print(f"| k | pct | MV/dp | GPU p50 | p95 | 预算@ {C:.0f}Hz | FG占用 | 可支撑in | 上限输出 | 判定 |")
    print("|---|---|---|---|---|---|---|---|---|---|")
    for r in rows:
        print(f"| {r['k']} | {r['pct']}% | {r['mv']} | {r['p50']:.2f} ms | {r['p95']:.2f} | "
              f"{r['budget']:.1f} ms | {r['use']*100:.0f}% | {r['max_in']:.0f}/s | "
              f"{r['max_out']:.0f}/s | {r['verdict']} |")

    if a.csv:
        os.makedirs(os.path.dirname(a.csv) or ".", exist_ok=True)
        with open(a.csv, "w", encoding="utf-8") as f:
            f.write("gpu,k,pct,mv,out_hz,p50_ms,p95_ms,max_ms,budget_ms,use_pct,"
                    "max_in_per_s,max_out_per_s,verdict\n")
            for r in rows:
                f.write(f"{a.gpu},{r['k']},{r['pct']},{r['mv']},{C:.0f},{r['p50']:.2f},"
                        f"{r['p95']:.2f},{r['max']:.2f},{r['budget']:.2f},{r['use']*100:.1f},"
                        f"{r['max_in']:.1f},{r['max_out']:.1f},{r['verdict']}\n")
        print(f"\n[cap] csv -> {a.csv}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
