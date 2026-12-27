#!/usr/bin/env python3
# -*- coding: utf-8 -*-
# ============================================================================
#  E:\mgpu_trackb_test\bench\perf\run_pbz_replay_win.py
#
#  PBZ(SL lane) raw 数据集离线重放 —— 伪影归因 A/B 单组执行器。
#  复用 bench\perf\prod_base.bat (fr_harness 假游戏, 加载 --data 数据集)
#     + bench\perf\cons_base.bat (mgpu_vrr_host 消费端, own Execute 插帧显示)。
#  与 run_scenarios_win.py 同一套 BASE_ENV / PURGE / 启停顺序，只跑一组。
#
#  用法(Windows cmd):
#    python run_pbz_replay_win.py --data E:\mgpu_dataset\pbz_slraw_20261221_052643 ^
#        --raw-sl 0 --tag raws0 --duration 20 --fg-k 4 --hz 30
#    --extra MGPU_MV_SIGN_X=-1  可重复，追加/覆盖环境变量(A/B)；结果落盘 logs\pbz_replay\<tag>\
# ============================================================================
import argparse
import os
import shutil
import subprocess
import sys
import time

ROOT = r"E:\mgpu_trackb_test"
PERF = os.path.join(ROOT, "bench", "perf")
PROD_BAT = os.path.join(PERF, "prod_base.bat")
CONS_BAT = os.path.join(PERF, "cons_base.bat")
GAME = r"E:\SteamLibrary\steamapps\common\Cyberpunk 2077\bin\x64"
LOGROOT = os.path.join(ROOT, "logs", "pbz_replay")
FRAMES = "1000000"

# 与 run_scenarios_win.py 一致：防止宿主 shell 残留变量串场
PURGE = [
    "MGPU_TRANSPORT_MODE", "MGPU_TRANSPORT", "MGPU_MV_LANE", "MGPU_DP_LANE",
    "MGPU_UI_LANE", "MGPU_MV_PROTO", "MGPU_DP_PROTO", "MGPU_UI_PROTO",
    "MGPU_FR_CODEC", "MGPU_MV_SCALE_PCT", "MGPU_XM_SLOTS", "MGPU_MV_RAW",
    "MGPU_UI_IMPL", "MGPU_MV_IMPL", "MGPU_DP_IMPL", "MGPU_FR_DELTA",
    "MGPU_HARNESS_HUDLESS", "MGPU_HOST_FG_K", "MGPU_DEPTH_FP16",
    "MGPU_MARKER", "MGPU_MARKER_READ", "MGPU_WGC_LAGMARK", "MGPU_PF_THREAD",
    "MGPU_PAIR_PROTO", "MGPU_PAIR_FLAGS", "MGPU_PAIR_MISS", "MGPU_PAIR_TEST_DEGRADE_EVERY",
    "MGPU_HARNESS_PATTERN", "MGPU_HARNESS_NODATA", "HARNESS_PAN_PX", "HARNESS_MV_MODE",
    "MGPU_COLOUR_DIRECT_SRV", "MGPU_COLOUR_D11",
    "MGPU_COLOUR_PROTO", "MGPU_COLOUR_SLOTS",
    "MGPU_HUDLESS_LUT",
    "MGPU_LUT_EVERY", "MGPU_PF_DEPTH", "MGPU_CREDIT", "MGPU_HAS_LIMITER", "MGPU_HOST_BUFFERS",
    "MGPU_FSR_REGULATE",
    "HARNESS_HZ", "HARNESS_HZ_SCRIPT", "HARNESS_HZ_RAND", "HARNESS_HZ_JITTER", "HARNESS_HZ_SEED",
    "HARNESS_W", "HARNESS_H", "HARNESS_EXTRA_ARGS",
    "MGPU_PACING_TRACE", "MGPU_EVENT_TRACE", "MGPU_LIM_TRACE", "MGPU_PROD_EVENTS",
    "MGPU_K_CEILING", "MGPU_K_CEIL_CAP_FPS", "MGPU_K_CEIL_CAP_MODE", "MGPU_K_CEIL_WARMUP_MS",
    "MGPU_K_CEIL_PREWARM_MS", "MGPU_K_CEIL_PREWARM_MIN_MS", "MGPU_K_CEIL_PREWARM_STEADY_N",
    "MGPU_K_CEIL_PROBE", "MGPU_K_CEIL_DOWN_BLOCK", "MGPU_K_CEILING_START_K",
    "MGPU_K_CEIL_CAP_UP", "MGPU_K_CEIL_PROACTIVE", "MGPU_K_CEIL_GAMMA", "MGPU_K_CEIL_RETRY_MS",
    "MGPU_FLIP_TRACE",
    "HARNESS_GPU_LOAD_COPIES", "HARNESS_PRESENT_SYNC",
    "HARNESS_WORK_MS", "HARNESS_WORK_FRAC",
    "MGPU_UI_PATCH", "MGPU_TAG_HUDLESS", "MGPU_MFG_PORT", "MGPU_OWN_UI_MODE",
    "HARNESS_MENU",
    "MGPU_COLOUR_IMPL",
    "MGPU_HARNESS_DATA",
    "HARNESS_SIZE_SCRIPT", "MGPU_HARNESS_MAX_FRAMES", "HARNESS_NO_MV", "HARNESS_NO_DEPTH",
    "HARNESS_DROP_MV_EVERY", "HARNESS_DROP_DEPTH_EVERY", "HARNESS_MV_DP_MISMATCH",
    "MGPU_WGC_LANE", "MGPU_WGC_PROFILE", "MGPU_WGC_QUEUE", "MGPU_DROP_SR_LANE_MV",
    "MGPU_RESTART_ON_LAYOUT", "MGPU_OWN_RECREATE", "MGPU_XEFG_COLD_RELOAD",
    "MGPU_HARNESS_RAW_SL",
]

# 公共环境：与 run_scenarios_win.py BASE_ENV 对齐(fr_direct 100% + UI sparse + 无 marker)
BASE_ENV = {
    "MGPU_FR_CODEC": "1",
    "MGPU_MV_IMPL": "fr_direct",
    "MGPU_DP_IMPL": "fr_direct",
    "MGPU_UI_PROTO": "codec",
    "MGPU_UI_IMPL": "fr_direct",
    "MGPU_MV_SCALE_PCT": "100",
    "MGPU_DEPTH_FP16": "1",
    "MGPU_HARNESS_HUDLESS": "1",
    "MGPU_RESTART_ON_LAYOUT": "0",
    "MGPU_MARKER": "0",
    "MGPU_MARKER_READ": "0",
    "MGPU_WGC_LAGMARK": "0",
    "MGPU_PF_THREAD": "1",
    "MGPU_COLOUR_DIRECT_SRV": "1",
    "MGPU_COLOUR_D11": "0",
    "MGPU_HUDLESS_LUT": "1",
    "MGPU_LUT_EVERY": "4",
    "MGPU_PF_DEPTH": "1",
    "MGPU_FSR_REGULATE": "1",
    "MGPU_HAS_LIMITER": "1",
    "MGPU_CREDIT": "1",
    # ★ 2026-12-23（性能/正确性对齐正式环境）：正式入口 = run_2077_inst_fr.bat
    #   → cons_2077_inst.bat（tag=fr）→ cons_2077.bat，实际组合：
    #   colour PROTO=stream + IMPL=fr_direct + POST_PRESENT=1；OWN_ASYNC=1；OWN_STREAM_EXEC=1；
    #   PF_THREAD=1 / PF_DEPTH=2 / PF_RATCHET=0；HOST_WAITABLE=1；OWN_WAITABLE=1；OWN_MAXLAT=4；
    #   OWN_PRESENT_SYNC=1 / OWN_PACE=0；HAS_LIMITER=1；HOST_BUFFERS=6；OWN_DEPTH_INV=1；
    #   MV/DP/UI=fr_direct（直写，非 staging 拷整槽）。
    "MGPU_COLOUR_PROTO": "stream",
    "MGPU_COLOUR_IMPL": "fr_direct",
    "MGPU_COLOUR_POST_PRESENT": "1",
    "MGPU_OWN_ASYNC": "1",
    "MGPU_OWN_STREAM_EXEC": "1",
    "MGPU_PF_DEPTH": "2",
    "MGPU_PF_RATCHET": "0",
    "MGPU_HOST_WAITABLE": "1",
    "MGPU_OWN_WAITABLE": "1",
    "MGPU_OWN_MAXLAT": "4",
    "MGPU_OWN_PRESENT_SYNC": "1",
    "MGPU_OWN_PACE": "0",
    "MGPU_HAS_LIMITER": "1",
    "MGPU_HOST_BUFFERS": "6",
    "MGPU_OWN_DEPTH_INV": "1",
    "MGPU_HARNESS_DATASET_COLOUR": "1",
}


def run(args, **kw):
    return subprocess.run(args, capture_output=True, text=True, errors="replace", **kw)


def proc_running(exe):
    r = run(["tasklist", "/FI", "IMAGENAME eq " + exe, "/NH"])
    return exe.lower() in (r.stdout or "").lower()


def kill(exe, force=True):
    run(["taskkill"] + (["/F"] if force else []) + ["/IM", exe])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--data", required=True, help="dataset dir (E:\\mgpu_dataset\\...)")
    ap.add_argument("--raw-sl", default="0", help="MGPU_HARNESS_RAW_SL: 0|1|2")
    ap.add_argument("--tag", default="", help="output subdir under logs\\pbz_replay")
    ap.add_argument("--duration", type=float, default=20.0)
    ap.add_argument("--warmup", type=float, default=5.0)
    ap.add_argument("--fg-k", default="4", help="MGPU_HOST_FG_K (default 4)")
    ap.add_argument("--hz", default="30", help="HARNESS_HZ (default 30)")
    ap.add_argument("--extra", action="append", default=[],
                    help="KEY=VAL env override (repeatable) for A/B")
    a = ap.parse_args()

    tag = a.tag or ("rawsl%s" % a.raw_sl)
    rdir = os.path.join(LOGROOT, tag)
    if os.path.isdir(rdir):
        shutil.rmtree(rdir)
    os.makedirs(rdir)

    env = os.environ.copy()
    for k in PURGE:
        env.pop(k, None)
    env.update(BASE_ENV)
    env.update({
        "MGPU_HARNESS_RAW_SL": str(a.raw_sl),
        "MGPU_HARNESS_DATA": a.data,
        "MGPU_HOST_FG_K": str(a.fg_k),
        "HARNESS_HZ": str(a.hz),
    })
    for kv in a.extra:
        if "=" in kv:
            k, v = kv.split("=", 1)
            env[k] = v
    env["MGPU_LOG_DIR"] = rdir
    env["MGPU_HOST_SECS"] = str(int(a.warmup + a.duration + 30))

    print("[pbz] tag=%s data=%s raw_sl=%s fg_k=%s hz=%s warmup=%s dur=%s" % (
        tag, a.data, a.raw_sl, a.fg_k, a.hz, a.warmup, a.duration), flush=True)
    print("[pbz] rdir=%s" % rdir, flush=True)
    for kv in a.extra:
        print("[pbz] extra %s" % kv, flush=True)

    for exe in ("mgpu_vrr_host.exe", "fr_harness.exe"):
        if proc_running(exe):
            kill(exe, True)
    time.sleep(1.0)

    prod_out = open(os.path.join(rdir, "prod_console.log"), "w", encoding="utf-8")
    cons_out = open(os.path.join(rdir, "cons_console.log"), "w", encoding="utf-8")
    p = c = None
    try:
        print("[pbz] [1/3] start producer(fr_harness --data) warmup %ds ..." % int(a.warmup), flush=True)
        p = subprocess.Popen(["cmd", "/c", PROD_BAT, FRAMES], cwd=GAME, env=env,
                             stdout=prod_out, stderr=subprocess.STDOUT)
        t0 = time.time()
        ready = False
        marker = b"set_game_fg(1)"          # harness: dataset loaded + producer started + DfSync
        pcl = os.path.join(rdir, "prod_console.log")
        while time.time() - t0 < max(a.warmup, 4.0) + 20.0:
            time.sleep(0.5)
            if p.poll() is not None:
                print("[pbz][err] producer exited early rc=%s (see prod_console.log)" % p.returncode, flush=True)
                return 2
            try:
                with open(pcl, "rb") as pf:
                    if marker in pf.read():
                        ready = True
                        break
            except OSError:
                pass
        if not ready:
            print("[pbz][warn] producer readiness marker not seen; starting consumer anyway", flush=True)
        time.sleep(1.5)   # settle so producer/DfSync are stable before consumer probes
        print("[pbz] [2/3] start consumer(own Execute) window 1980,0 1800x1000 for %ds ..." % int(a.duration), flush=True)
        c = subprocess.Popen(["cmd", "/c", CONS_BAT], cwd=GAME, env=env,
                             stdout=cons_out, stderr=subprocess.STDOUT)
        t0 = time.time()
        nxt = t0 + 5.0
        while time.time() - t0 < a.duration:
            time.sleep(0.5)
            if time.time() >= nxt:
                nxt = time.time() + 5.0
                print("[pbz] ... running %ds/%ds prod=%s cons=%s" % (
                    int(time.time() - t0), int(a.duration),
                    "on" if p.poll() is None else "EXIT",
                    "on" if c.poll() is None else "EXIT"), flush=True)
        print("[pbz] [3/3] stopping ...", flush=True)
    finally:
        for exe in ("mgpu_vrr_host.exe", "fr_harness.exe"):
            if proc_running(exe):
                kill(exe, True)
        for pr in (c, p):
            if pr is not None:
                try:
                    pr.wait(timeout=10)
                except Exception:
                    pass
        for f in (prod_out, cons_out):
            try:
                f.close()
            except Exception:
                pass

    with open(os.path.join(rdir, "run_meta.txt"), "w", encoding="utf-8") as f:
        f.write("tag=%s\ndata=%s\nraw_sl=%s\nfg_k=%s\nhz=%s\nduration_s=%s\nnote=%s\n" % (
            tag, a.data, a.raw_sl, a.fg_k, a.hz, a.duration, a.extra))
    print("[pbz] done -> %s" % rdir, flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
