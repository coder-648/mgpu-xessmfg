#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""CP2077 long real-machine run: launch -> enter world -> menu/scene switching.

Flow:
  1) prod_2077.bat launches Cyberpunk2077.exe (producer side env, 4K DLAA + FG ON).
  2) Wait until the game window appears (start of launch/shader-cache/main menu),
     then start cons_2077.bat immediately so capture covers the whole session.
  3) cons_2077.bat runs mgpu_vrr_host.exe with the default WGC profile
     (MGPU_WGC_PROFILE=lowlat, MGPU_WGC_LANE=1, MGPU_WGC_LAGMARK=0,
      MGPU_COLOUR_PROTO=wgc, MARKER_READ=1, MV 100%) for --seconds.
     If the consumer exits early before the producer ring is ready
     ("xm producer not ready" / "game window not found"), retry until the deadline.
  4) Archive logs and write long_summary.txt / long_events.txt with extended
     stability metrics (menu 1X <-> FG, rate windows, pair gaps, latency, marker,
     WGC lane counters, device-removed / fatal checks).
"""
import argparse
import ctypes
import datetime
import os
import re
import shutil
import subprocess
import sys
import time
from ctypes import wintypes

ROOT = os.path.dirname(os.path.abspath(__file__))
GAME_EXE = "Cyberpunk2077.exe"
ORCH_LOG = ""

user32 = ctypes.WinDLL("user32", use_last_error=True)
kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
EnumWindowsProc = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
PROCESS_QUERY_LIMITED_INFORMATION = 0x1000


def log(msg):
    line = "[%s] %s" % (datetime.datetime.now().strftime("%H:%M:%S"), msg)
    print(line, flush=True)
    if ORCH_LOG:
        try:
            with open(ORCH_LOG, "a", encoding="utf-8") as f:
                f.write(line + "\n")
        except Exception:
            pass


def proc_running(image):
    try:
        out = subprocess.check_output(
            ["tasklist", "/FI", "IMAGENAME eq %s" % image],
            stderr=subprocess.DEVNULL, text=True, errors="ignore")
        return image.lower() in out.lower()
    except Exception:
        return False


def _process_exe(pid):
    h = kernel32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, int(pid))
    if not h:
        return ""
    try:
        buf = ctypes.create_unicode_buffer(1024)
        size = wintypes.DWORD(len(buf))
        if kernel32.QueryFullProcessImageNameW(h, 0, buf, ctypes.byref(size)):
            return buf.value
    finally:
        kernel32.CloseHandle(h)
    return ""


def find_game_window(exe_name):
    found = []

    def _cb(hwnd, lparam):
        if not user32.IsWindowVisible(hwnd):
            return True
        pid = wintypes.DWORD(0)
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
        if pid.value == 0:
            return True
        path = _process_exe(pid.value)
        if path and os.path.basename(path).lower() == exe_name.lower():
            found.append(hwnd)
            return False
        return True

    user32.EnumWindows(EnumWindowsProc(_cb), 0)
    return found[0] if found else None


def read_text(path):
    for enc in ("utf-8", "gbk", "mbcs", "latin-1"):
        try:
            with open(path, "r", encoding=enc, errors="ignore") as f:
                return f.read()
        except Exception:
            pass
    return ""


def last_match(lines, needle):
    out = None
    for ln in lines:
        if needle in ln:
            out = ln
    return out


def _stats(vals):
    if not vals:
        return None
    v = sorted(vals)
    n = len(v)

    def pct(p):
        return v[min(n - 1, max(0, int(round(p * (n - 1)))))]

    return {"n": n, "min": round(v[0], 2), "med": round(pct(0.5), 2),
            "mean": round(sum(v) / n, 2), "p99": round(pct(0.99), 2),
            "max": round(v[-1], 2)}


def summarize_long(text):
    lines = text.splitlines()
    s = {}
    s["exit_line"] = last_match(lines, "exit=")
    s["plan"] = last_match(lines, "[host] plan:")
    s["pair_proto"] = last_match(lines, "[pair-proto]")
    s["wgc_profile"] = last_match(lines, "[wgc] profile=")
    s["marker_last"] = last_match(lines, "[pair] marker:")
    s["lat_last"] = last_match(lines, "[lat]")
    s["rate_first"] = next((ln for ln in lines if "[host] rate=" in ln), None)
    s["rate_last"] = last_match(lines, "[host] rate=")
    s["done_line"] = last_match(lines, "[host] done frames=")
    s["segment_done"] = last_match(lines, "[host] segment done")
    s["pf_joined"] = last_match(lines, "PF thread joined")

    # ---- session / menu transitions ----
    s["session_connected_lines"] = [ln for ln in lines if "ConnectedRun" in ln][:4]
    s["menu_1x_count"] = sum(1 for ln in lines if "[host] 1X:" in ln)
    s["menu_fg_on_count"] = sum(1 for ln in lines if "[host] FG on:" in ln)
    s["own_1x_present_count"] = sum(1 for ln in lines if "[own] 1X present" in ln)
    s["ring_starve_1x_count"] = sum(1 for ln in lines if "ring starve -> 1X" in ln)
    s["pub_stall_lines"] = [ln for ln in lines if "pub stall" in ln][:8]
    s["window_readopt_lines"] = [ln for ln in lines if "game window re-adopt" in ln][:8]
    s["ctl_lines"] = [ln for ln in lines if "[host] ctl " in ln][:12]

    # ---- WGC lane counters ----
    lane_lines = [ln for ln in lines if "[wgc-lane]" in ln]
    max_colq = max_rawdrop = max_dup = max_rawq = 0
    for ln in lane_lines:
        m = re.search(r"colq=(\d+) rawq=(\d+) raw_drop=(\d+) dup=(\d+)", ln)
        if m:
            max_colq = max(max_colq, int(m.group(1)))
            max_rawq = max(max_rawq, int(m.group(2)))
            max_rawdrop = max(max_rawdrop, int(m.group(3)))
            max_dup = max(max_dup, int(m.group(4)))
    s["wgc_lane_last"] = lane_lines[-1] if lane_lines else None
    s["wgc_lane_max_colq"] = max_colq
    s["wgc_lane_max_rawq"] = max_rawq
    s["wgc_lane_max_raw_drop"] = max_rawdrop
    s["wgc_lane_max_dup"] = max_dup

    # ---- pair2 strict windows ----
    gap_windows = 0
    gap_frames = 0
    strict_n = 0
    strict_min = 100.0
    strict_last = None
    for ln in lines:
        m = re.search(r"\[pair2\] strict: seq1=(\d+) gap=(\d+) fallback=(\d+) miss=(\d+) "
                      r"degraded=(\d+) reanchor=(\d+) -> ([0-9.]+)%", ln)
        if m:
            strict_n += 1
            g = int(m.group(2))
            if g > 0:
                gap_windows += 1
                gap_frames += g
            strict_min = min(strict_min, float(m.group(7)))
            strict_last = ln
    s["pair2_strict_windows"] = strict_n
    s["pair2_gap_windows"] = gap_windows
    s["pair2_gap_frames"] = gap_frames
    s["pair2_strict_min_pct"] = strict_min if strict_n else None
    s["pair2_strict_last"] = strict_last
    s["pair2_degraded_lines"] = [ln for ln in lines if "pair2] v2 degraded" in ln][:6]

    # ---- [host] rate windows ----
    out_meas_vals = []
    k_hist = {}
    low_windows = []
    for idx, ln in enumerate(lines):
        if "[host] rate=" not in ln:
            continue
        m_om = re.search(r"out_meas=([0-9.]+)", ln)
        m_k = re.search(r"\bk=(\d+)", ln)
        if not m_om:
            continue
        om = float(m_om.group(1))
        out_meas_vals.append(om)
        if m_k:
            k = int(m_k.group(1))
            k_hist[k] = k_hist.get(k, 0) + 1
        if om < 110.0 and len(low_windows) < 20:
            low_windows.append((idx + 1, ln))
    s["rate_windows"] = len(out_meas_vals)
    s["out_meas_stats"] = _stats(out_meas_vals)
    s["k_hist"] = k_hist
    s["rate_low_windows(<110)"] = ["line %d: %s" % (i, ln) for i, ln in low_windows]

    # ---- [lat] windows ----
    wgc_vals = []
    rap_vals = []
    for ln in lines:
        m = re.search(r"\[lat\] wgc_cap=([0-9.]+)ms\(max ([0-9.]+) n=(\d+)\) \| "
                      r"real_at_present=([0-9.]+)ms\(max ([0-9.]+) n=(\d+)\)", ln)
        if m:
            wgc_vals.append(float(m.group(1)))
            rap_vals.append(float(m.group(4)))
    s["lat_windows"] = len(wgc_vals)
    s["wgc_cap_win_stats"] = _stats(wgc_vals)
    s["real_at_present_win_stats"] = _stats(rap_vals)

    # ---- own take (menu stall check) ----
    take_avgs = []
    take_maxs = []
    for ln in lines:
        m = re.search(r"\[own\] take: avg=([0-9.]+)ms max=([0-9.]+)ms", ln)
        if m:
            take_avgs.append(float(m.group(1)))
            take_maxs.append(float(m.group(2)))
    s["own_take_avg_stats"] = _stats(take_avgs)
    s["own_take_max_stats"] = _stats(take_maxs)

    # ---- fatal / device removed ----
    s["dev_removed_lines"] = [ln for ln in lines if "dev_removed=1" in ln][:6]
    s["device_removed_hits"] = sum(
        1 for ln in lines
        if ("DEVICE_REMOVED" in ln or "DEVICE_HUNG" in ln or "0x887A0005" in ln
            or "0x887A0006" in ln or "0x887A0007" in ln))
    s["fatal_lines"] = [ln for ln in lines
                        if ("Execute failed" in ln or "FAILED" in ln or "fatal" in ln.lower())][:10]
    s["of_lines"] = sorted(set(ln for ln in lines if "[of]" in ln))[:6]
    return s


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--seconds", type=int, default=1200,
                    help="consumer run length (MGPU_HOST_SECS), default 1200s (20 min)")
    ap.add_argument("--log-dir", default="",
                    help="log session dir (default logs\\game2077_long_<stamp>)")
    ap.add_argument("--note", default="")
    ap.add_argument("--window-timeout", type=int, default=300,
                    help="max seconds to wait for the game window after launch")
    ap.add_argument("--no-launch", action="store_true",
                    help="do not launch the game; attach to the running Cyberpunk2077.exe")
    a = ap.parse_args()

    os.chdir(ROOT)
    stamp = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
    logdir = a.log_dir or os.path.join(ROOT, "logs", "game2077_long_" + stamp)
    os.makedirs(logdir, exist_ok=True)
    global ORCH_LOG
    ORCH_LOG = os.path.join(logdir, "orchestrator.log")
    cons_log = os.path.join(logdir, "game2077_consumer.log")

    log("=== long run start: seconds=%d logdir=%s note=%s ===" % (a.seconds, logdir, a.note))
    amb = {k: v for k, v in os.environ.items() if k.startswith("MGPU_") or k == "HARNESS_HZ"}
    if amb:
        log("ambient env: %s" % amb)

    # 1) kill leftover consumer host, then launch game (unless attaching)
    subprocess.call(["taskkill", "/F", "/IM", "mgpu_vrr_host.exe"],
                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    if a.no_launch:
        if find_game_window(GAME_EXE) is None:
            log("FAIL: Cyberpunk2077 window not found (--no-launch)")
            return 2
        log("attached to running game window")
    else:
        if proc_running(GAME_EXE):
            log("FAIL: Cyberpunk2077.exe already running; close it first")
            return 2
        genv = os.environ.copy()
        genv["MGPU_LOG_DIR"] = logdir
        log("launching game via prod_2077.bat (MGPU_LOG_DIR=%s)" % logdir)
        rc = subprocess.call(["cmd", "/c", os.path.join(ROOT, "prod_2077.bat")],
                             cwd=ROOT, env=genv)
        log("prod_2077.bat rc=%d" % rc)
        t0 = time.time()
        hwnd = None
        saw_proc = False
        while time.time() - t0 < a.window_timeout:
            if proc_running(GAME_EXE):
                saw_proc = True
            hwnd = find_game_window(GAME_EXE)
            if hwnd is not None:
                break
            time.sleep(1.0)
        if hwnd is None:
            log("FAIL: game window not found within %ds (proc_seen=%s)" % (a.window_timeout, saw_proc))
            return 3
        log("game window found hwnd=0x%X %.1fs after launch -> starting consumer" % (hwnd, time.time() - t0))

    # 2) consumer loop with early-failure retries inside the deadline
    t_start = time.time()
    deadline = t_start + max(20, a.seconds)
    attempt = 0
    last_rc = None
    while True:
        remaining = int(deadline - time.time())
        if remaining < 15:
            log("deadline reached (remaining=%ds); stop" % remaining)
            break
        attempt += 1
        env = os.environ.copy()
        env["MGPU_LOG_DIR"] = logdir
        env["MGPU_HOST_SECS"] = str(remaining)
        # explicit final defaults (same as cons_2077.bat; recorded for auditability)
        env["MGPU_WGC_PROFILE"] = "lowlat"
        env["MGPU_WGC_LANE"] = "1"
        env["MGPU_WGC_LAGMARK"] = "0"
        env["MGPU_COLOUR_PROTO"] = "wgc"
        env.pop("MGPU_WGC_VERIFY", None)
        env.pop("MGPU_WGC_VERIFY_MVDP", None)
        log("consumer attempt %d start (MGPU_HOST_SECS=%d)" % (attempt, remaining))
        t_a = time.time()
        rc = subprocess.call(["cmd", "/c", os.path.join(ROOT, "cons_2077.bat")],
                             cwd=ROOT, env=env)
        dt = time.time() - t_a
        last_rc = rc
        log("consumer attempt %d exit rc=%d elapsed=%.1fs" % (attempt, rc, dt))
        if os.path.exists(cons_log):
            try:
                shutil.copy2(cons_log, os.path.join(
                    logdir, "game2077_consumer_attempt%d.log" % attempt))
            except Exception as e:
                log("copy attempt log failed: %s" % e)
        text = read_text(cons_log) if os.path.exists(cons_log) else ""
        early_fail = (dt < 90.0) and (dt < remaining - 30) and any(s in text for s in (
            "xm producer not ready", "game window not found", "dev_removed=1"))
        if not early_fail:
            break
        if not proc_running(GAME_EXE):
            log("game process is gone; stop retrying")
            break
        log("early consumer failure (producer/window not ready) -> retry in 8s")
        time.sleep(8.0)

    # 3) archive + summary
    elapsed_total = time.time() - t_start
    log("consumer loop finished rc=%s elapsed_total=%.1fs" % (last_rc, elapsed_total))
    text = read_text(cons_log) if os.path.exists(cons_log) else ""
    s = summarize_long(text)
    out = os.path.join(logdir, "long_summary.txt")
    with open(out, "w", encoding="utf-8") as f:
        f.write("run_note=%s\n" % a.note)
        f.write("stamp=%s\n" % stamp)
        f.write("seconds_requested=%d\n" % a.seconds)
        f.write("elapsed_s=%.1f\n" % elapsed_total)
        f.write("attempts=%d\n" % attempt)
        for k, v in s.items():
            f.write("%s: %s\n" % (k, v))
    ev = os.path.join(logdir, "long_events.txt")
    keys = ("[host] session:", "[host] 1X", "[host] FG on", "[own] 1X present",
            "pub stall", "ring starve", "[host] game window", "[wgc] profile=",
            "ConnectedRun (ready", "[host] ctl ", "[host] done frames",
            "game window re-adopt", "[host] segment done")
    with open(ev, "w", encoding="utf-8") as f:
        for i, ln in enumerate(text.splitlines()):
            if any(k in ln for k in keys):
                f.write("%d: %s\n" % (i + 1, ln))
    log("summary -> %s ; events -> %s" % (out, ev))
    for k in ("exit_line", "wgc_profile", "wgc_lane_last", "marker_last",
              "pair2_strict_last", "out_meas_stats", "k_hist",
              "wgc_cap_win_stats", "real_at_present_win_stats",
              "menu_1x_count", "menu_fg_on_count", "own_1x_present_count",
              "device_removed_hits", "fatal_lines"):
        log("  %-28s %s" % (k, s.get(k)))
    log("=== long run done ===")
    return 0


if __name__ == "__main__":
    sys.exit(main())
