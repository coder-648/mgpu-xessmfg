#!/usr/bin/env python3
# ============================================================================
#  E:\mgpu_trackb_test\bench\perf\run_matrix_win.py
#
#  在复现台（Windows，Python 3.10）上按 55_PERF_MATRIX_PLAN.md §3 跑 7 组矩阵。
#  与仓库 tools/perf/run_matrix.sh 的差别：
#    · 不做 export，而是把 env 传给 cmd /c prod_base.bat / cons_base.bat
#      （两个底座 bat 已改成 `if not defined`，外部值优先）；
#    · 每个 run 的 MGPU_LOG_DIR 指向 logs\matrix\<tag>\，日志/CSV 直接落位；
#    · 消费者先优雅关闭（taskkill 不加 /F = WM_CLOSE），12s 不退才 /F 并记录 FORCED。
#
#  用法（cmd）：
#     cd /d E:\mgpu_trackb_test
#     python bench\perf\run_matrix_win.py --duration 40 --warmup 4
#     python bench\perf\run_matrix_win.py --only 05_raw_100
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
LOGROOT = os.path.join(ROOT, "logs", "matrix")
FRAMES = "1000000"

# tag, proto, pct, env, expect_lanes
#   pct 是"MV/Depth 内容分辨率 = 渲染的百分比"；4K 默认 auto=33%，所以 100% 显式设置。
CASES = [
    ("00_legacy_auto", "legacy", "auto", {"MGPU_FR_CODEC": "0"}, "1/1/1"),
    ("01_legacy_100", "legacy", 100, {"MGPU_FR_CODEC": "0", "MGPU_MV_SCALE_PCT": "100"}, "1/1/1"),
    ("02_legacy_50", "legacy", 50, {"MGPU_FR_CODEC": "0", "MGPU_MV_SCALE_PCT": "50"}, "1/1/1"),
    ("03_fr_100", "fr", 100, {"MGPU_FR_CODEC": "1", "MGPU_MV_SCALE_PCT": "100"}, "2/2/2"),
    ("04_fr_50", "fr", 50, {"MGPU_FR_CODEC": "1", "MGPU_MV_SCALE_PCT": "50"}, "2/2/2"),
    ("05_raw_100", "raw", 100, {"MGPU_TRANSPORT_MODE": "raw", "MGPU_FR_CODEC": "0",
                               "MGPU_MV_SCALE_PCT": "100"}, "4/4/1"),
    ("06_raw_50", "raw", 50, {"MGPU_TRANSPORT_MODE": "raw", "MGPU_FR_CODEC": "0",
                              "MGPU_MV_SCALE_PCT": "50"}, "4/4/1"),
    ("07_rs_50", "rs", 50, {"MGPU_TRANSPORT_MODE": "resample", "MGPU_FR_CODEC": "0",
                            "MGPU_MV_SCALE_PCT": "50"}, "3/3/3"),
    # ★ 2026-12-14：lock_frame 式 fr——UAV 直写共享槽 + 直读共享槽解码（无 staging/DMA）
    ("08_fr_direct_50", "fr_direct", 50, {"MGPU_FR_CODEC": "1", "MGPU_MV_IMPL": "fr_direct",
                                         "MGPU_DP_IMPL": "fr_direct",
                                         "MGPU_MV_SCALE_PCT": "50"}, "5/5/2"),
    ("09_fr_direct_100", "fr_direct", 100, {"MGPU_FR_CODEC": "1", "MGPU_MV_IMPL": "fr_direct",
                                           "MGPU_DP_IMPL": "fr_direct",
                                           "MGPU_MV_SCALE_PCT": "100"}, "5/5/2"),
    # ★ B: UI patch sparse (R10+alpha sparse, fr_direct)
    ("10_fr_direct_patch", "fr_direct", 100, {"MGPU_FR_CODEC": "1", "MGPU_MV_IMPL": "fr_direct",
                                           "MGPU_DP_IMPL": "fr_direct", "MGPU_UI_PROTO": "codec",
                                           "MGPU_UI_IMPL": "fr_direct", "MGPU_HARNESS_HUDLESS": "1",
                                           "MGPU_MV_SCALE_PCT": "100"}, "5/5/5"),
]

# 每项开始前从环境里剔除，避免上一项/调用者 shell 污染
PURGE = ["MGPU_TRANSPORT_MODE", "MGPU_TRANSPORT", "MGPU_MV_LANE", "MGPU_DP_LANE",
         "MGPU_UI_LANE", "MGPU_MV_PROTO", "MGPU_DP_PROTO", "MGPU_UI_PROTO",
         "MGPU_FR_CODEC", "MGPU_MV_SCALE_PCT", "MGPU_XM_SLOTS", "MGPU_MV_RAW",
         "MGPU_UI_IMPL", "MGPU_MV_IMPL", "MGPU_DP_IMPL", "MGPU_FR_DELTA", "MGPU_HARNESS_HUDLESS",
         "HARNESS_HZ", "HARNESS_HZ_SCRIPT", "HARNESS_HZ_JITTER", "HARNESS_HZ_SEED",
         "HARNESS_GPU_LOAD_COPIES", "HARNESS_PRESENT_SYNC",
         "HARNESS_WORK_MS", "HARNESS_WORK_FRAC"]


def run(args, **kw):
    return subprocess.run(args, capture_output=True, text=True, errors="replace", **kw)


def proc_running(exe):
    r = run(["tasklist", "/FI", "IMAGENAME eq " + exe, "/NH"])
    return exe.lower() in (r.stdout or "").lower()


def kill(exe, force):
    args = ["taskkill"] + (["/F"] if force else []) + ["/IM", exe]
    run(args)


def stop_graceful(exe, timeout_s=12.0):
    """先 WM_CLOSE，超时才 /F。返回 True=优雅退出。"""
    if not proc_running(exe):
        return True
    kill(exe, force=False)
    t0 = time.time()
    while time.time() - t0 < timeout_s:
        if not proc_running(exe):
            return True
        time.sleep(0.5)
    kill(exe, force=True)
    time.sleep(0.5)
    return False


def plan_lanes(log_path):
    lanes = ""
    if not os.path.isfile(log_path):
        return lanes
    with open(log_path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            if "[host] plan:" in line and "mv(" in line:
                lanes = line.strip()
    return lanes


def run_one(tag, proto, pct, extra, exp, duration, warmup, dry):
    rdir = os.path.join(LOGROOT, tag)
    print("==== %s proto=%s pct=%s expect_lanes=%s" % (tag, proto, pct, exp), flush=True)
    if dry:
        print("  MGPU_LOG_DIR=%s %s" % (rdir, " ".join("%s=%s" % kv for kv in extra.items())))
        print("  %s %s  +  %s" % (PROD_BAT, FRAMES, CONS_BAT))
        return True

    if os.path.isdir(rdir):
        shutil.rmtree(rdir)
    os.makedirs(rdir)

    env = os.environ.copy()
    for k in PURGE:
        env.pop(k, None)
    env["MGPU_LOG_DIR"] = rdir
    env["MGPU_HOST_SECS"] = str(duration + 60)   # 由我们 kill，bat 里只做兜底
    env.update(extra)
    env["MGPU_GAME_EXE"] = "fr_harness.exe"

    prod_out = open(os.path.join(rdir, "prod_console.log"), "w", encoding="utf-8")
    cons_out = open(os.path.join(rdir, "cons_console.log"), "w", encoding="utf-8")
    p = c = None
    forced = False
    try:
        p = subprocess.Popen(["cmd", "/c", PROD_BAT, FRAMES], cwd=GAME, env=env,
                             stdout=prod_out, stderr=subprocess.STDOUT)
        time.sleep(warmup)
        if p.poll() is not None:
            print("  [err] 生产者提前退出 rc=%s（看 prod_console.log）" % p.returncode)
            return False
        c = subprocess.Popen(["cmd", "/c", CONS_BAT], cwd=GAME, env=env,
                             stdout=cons_out, stderr=subprocess.STDOUT)
        time.sleep(duration)
        forced = not stop_graceful("mgpu_vrr_host.exe")
        time.sleep(2.0)
        kill("fr_harness.exe", force=True)
    finally:
        for f in (prod_out, cons_out):
            try:
                f.close()
            except OSError:
                pass
        for pr in (c, p):
            if pr is not None:
                try:
                    pr.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    pass

    with open(os.path.join(rdir, "run_meta.txt"), "w", encoding="utf-8") as f:
        f.write("proto=%s\npct=%s\nexpect_lanes=%s\nduration_s=%s\nenv=%s\nforced=%s\n" % (
            proto, pct, exp, duration,
            " ".join("%s=%s" % kv for kv in extra.items()), int(forced)))

    need = ["perf_producer.csv", "perf_consumer.csv",
            "xess_mfg_producer.log", "harness_consumer.log"]
    missing = [n for n in need if not os.path.isfile(os.path.join(rdir, n))]
    lanes = plan_lanes(os.path.join(rdir, "harness_consumer.log"))
    print("  -> %s" % rdir)
    if lanes:
        print("  %s" % lanes)
        import re
        m = re.findall(r"(?:mv|dp|ui)\(p\d+ i\d+ w\d+ h\d+ pc\d+ sl\d+ f\d+ L(\d+)\)", lanes)
        got = "/".join(m)
        if got and got != exp:
            print("  [warn] LANE MISMATCH expect=%s got=%s" % (exp, got))
    if missing:
        print("  [warn] 缺文件：%s" % ", ".join(missing))
    if forced:
        print("  [warn] 消费者未优雅退出（teardown 可能未执行）")
    return not missing


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--duration", type=float, default=40.0)
    ap.add_argument("--warmup", type=float, default=4.0)
    ap.add_argument("--only", default="")
    ap.add_argument("--dry-run", action="store_true")
    a = ap.parse_args()

    if not os.path.isfile(PROD_BAT) or not os.path.isfile(CONS_BAT):
        print("[err] 缺底座 bat：%s / %s" % (PROD_BAT, CONS_BAT))
        return 2
    if proc_running("Cyberpunk2077.exe"):
        print("[err] Cyberpunk2077.exe 正在运行：矩阵必须用复现台（fr_harness），先关游戏")
        return 2
    if proc_running("mgpu_vrr_host.exe") or proc_running("fr_harness.exe"):
        print("[warn] 有残留进程，先清掉")
        kill("mgpu_vrr_host.exe", force=True)
        kill("fr_harness.exe", force=True)
        time.sleep(1)

    only = {s.strip() for s in a.only.split(",") if s.strip()}
    ok = True
    for tag, proto, pct, extra, exp in CASES:
        if only and tag not in only:
            continue
        ok = run_one(tag, proto, pct, extra, exp, a.duration, a.warmup, a.dry_run) and ok

    print("\n完成。汇总：")
    print("  python tools\\perf\\summarize_matrix.py %s --csv %s\\matrix.csv --md %s\\matrix.md"
          % (LOGROOT, LOGROOT, LOGROOT))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())

