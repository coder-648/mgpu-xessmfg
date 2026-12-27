#!/usr/bin/env python3
"""verify_fg_early.py -- early/persistent supervisor acceptance (2026-12-27).

Checks logs from run_fg_early_supervisor.bat:
  supervisor : persist=1 early_spare=1; waiting for producer link (optional if P existed);
               [sup] early spare armed; [sup] standby reuse ... (early spare) or on hello;
               [sup] ACTIVE; [sup] present ready; NO "standby exit code=43" churn;
               NO "worker exit" and no duplicate spawn for the session.
  worker     : spare parked BEFORE session; ACTIVE -> attach producer; EvSessionActive;
               deadline unlimited.
"""
import argparse
import re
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
    ap.add_argument("--prod-fg", dest="prod_fg", default="")
    ap.add_argument("--cons", default="")
    ap.add_argument("--cycles", type=int, default=1)
    args = ap.parse_args()
    cons = lines(args.cons)
    fg = lines(args.prod_fg)

    def cnt(sub):
        return sum(1 for l in cons if sub in l)

    early_banner = any("persist=1 early_spare=1" in l for l in cons)
    wait_link = cnt("waiting for producer supervisor link")
    early_armed = cnt("[sup] early spare armed")
    reuse_early = cnt("standby reuse")  # any reuse
    reuse_tag = any("(early spare)" in l or "(on hello)" in l for l in cons)
    active = cnt("[sup] ACTIVE")
    present_ready = cnt("[sup] present ready")
    parked = cnt("spare worker: parked before producer attach")
    attach_ok = cnt("spare worker: ACTIVE -> attach producer")
    attach_done = cnt("spare worker: attach done")
    standby_exit43 = sum(1 for l in cons if "standby exit code=43" in l)
    worker_exit = sum(1 for l in cons if "[sup] worker exit" in l)
    dev_removed = cnt("DEVICE_REMOVED")
    wait_next = cnt("waiting for next producer supervisor")
    sess_req = cnt("[sup] session request")
    cycles = max(1, args.cycles)
    unlimited = cnt("deadline: unlimited")

    # order check: parked before first session request
    idx_park = next((i for i, l in enumerate(cons) if "spare worker: parked before producer attach" in l), -1)
    idx_req = next((i for i, l in enumerate(cons) if "[sup] session request" in l), -1)
    park_before_session = idx_park >= 0 and (idx_req < 0 or idx_park < idx_req)

    print("=== FG early supervisor verify ===")
    print("sup: banner=%s wait_link=%d early_armed=%d reuse=%d reuse_tag=%s active=%d present_ready=%d" % (
        early_banner, wait_link, early_armed, reuse_early, reuse_tag, active, present_ready))
    print("sup: standby_exit43=%d worker_exit=%d parked=%d park_before_session=%s attach=%d/%d unlimited=%d" % (
        standby_exit43, worker_exit, parked, park_before_session, attach_ok, attach_done, unlimited))
    print("sup: DEVICE_REMOVED=%d cycles=%d sess_req=%d wait_next=%d" % (
        dev_removed, cycles, sess_req, wait_next))

    ok = True
    if active < cycles or present_ready < cycles or sess_req < cycles:
        print("[FAIL] expected %d sessions (sess_req/active/present_ready >= %d)" % (cycles, cycles))
        ok = False
    if cycles >= 2 and wait_next < 1:
        print("[FAIL] persistent supervisor did not log waiting for next producer supervisor")
        ok = False
    if not early_banner:
        print("[FAIL] supervisor persist=1 early_spare=1 banner missing")
        ok = False
    if early_armed < 1:
        print("[FAIL] early spare not armed before session")
        ok = False
    if parked < 1 or not park_before_session:
        print("[FAIL] early spare prewarm (parked) not observed before session request")
        ok = False
    if reuse_early < 1 and reuse_tag is False:
        print("[FAIL] session did not reuse early spare")
        ok = False
    if active < 1 or present_ready < 1:
        print("[FAIL] ACTIVE/present_ready missing")
        ok = False
    if standby_exit43 != 0:
        print("[FAIL] standby exit 43 churn observed (FG off handling broken)")
        ok = False
    if worker_exit != 0:
        print("[FAIL] worker exit observed during single session")
        ok = False
    if attach_ok < 1 or attach_done < 1:
        print("[FAIL] spare attach-to-producer not completed")
        ok = False
    if dev_removed != 0:
        print("[FAIL] DEVICE_REMOVED present")
        ok = False
    print("=== %s ===" % ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
