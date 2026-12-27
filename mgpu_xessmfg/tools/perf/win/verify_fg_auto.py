#!/usr/bin/env python3
"""verify_fg_auto.py -- producer autolaunch + bound process-binding acceptance."""
import argparse
import glob
import os
import sys


def lines(path):
    try:
        with open(path, "r", encoding="utf-8", errors="ignore") as f:
            return f.read().splitlines()
    except OSError:
        return []


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--prod", default="")
    ap.add_argument("--cons", default="")
    ap.add_argument("--worker-dir", dest="worker_dir", default="")
    args = ap.parse_args()
    prod = lines(args.prod)
    cons = lines(args.cons)
    def cnt(src, sub):
        return sum(1 for l in src if sub in l)
    prod_auto = cnt(prod, "autolaunch consumer supervisor")
    prod_job = cnt(prod, "job=1")
    cons_all = lines(os.path.join(args.worker_dir, "harness_consumer.log")) if args.worker_dir else cons
    banner = cnt(cons, "bound=1 game_pid=")
    early = cnt(cons, "[sup] early spare armed")
    reuse = cnt(cons, "standby reuse")
    active = cnt(cons, "[sup] ACTIVE")
    present = cnt(cons, "[sup] present ready")
    exit_bound = cnt(cons, "game process exited") + cnt(cons, "bound exit 0") + cnt(cons, "bound: game process exited")
    worker_logs = glob.glob(os.path.join(args.worker_dir, "worker_*.log")) if args.worker_dir else []
    worker_has_bus = 0
    for p in worker_logs:
        worker_has_bus += sum(1 for l in lines(p) if "bus worker ON" in l)
    print("=== FG auto-autolaunch verify ===")
    print("prod: autolaunch=%d job_assigned=%d" % (prod_auto, prod_job))
    print("sup : bound_banner=%d early_armed=%d reuse=%d active=%d present_ready=%d graceful_exit_log=%d" % (
        banner, early, reuse, active, present, exit_bound))
    print("worker logs=%d (bus_worker_on=%d)" % (len(worker_logs), worker_has_bus))
    print("note: hard-kill exit: Job KILL_ON_JOB_CLOSE kills S immediately (no graceful log);")
    print("      run_fg_auto_test.bat's tasklist check verifies supervisor exited.")
    ok = True
    for cond, msg in (
        (prod_auto >= 1, "producer did not log autolaunch"),
        (prod_job >= 1, "autolaunch job assignment failed"),
        (banner >= 1, "supervisor bound banner missing"),
        (early >= 1, "early spare not armed"),
        (reuse >= 1, "session did not reuse early spare"),
        (active >= 1, "ACTIVE missing"),
        (present >= 1, "present_ready missing"),
        ((len(worker_logs) == 0) or (worker_has_bus >= 1), "worker logs split missing worker content"),
    ):
        if not cond:
            print("[FAIL] " + msg)
            ok = False
    print("=== %s ===" % ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
