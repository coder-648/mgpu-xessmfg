#!/usr/bin/env python3
"""verify_fg_data_invalid.py -- FG data validity / DataHold1X acceptance (2026-12-27).

Checks reproduction-bench logs (run_fg_data_invalid.bat):
  producer : [fg-data] P: data invalid ... reason=... + invalid_total > 0
             (harness: [harness] data-script -> ...)
  consumer : [fg-data] hold reason=<r> ... / [fg-data] recovered ... / [fg-data] C: holding=1 ...
             session/worker unchanged (no worker restart / no teardown / no exec fail explosion)
Pass criteria (override with --allow-missing-reasons):
  * producer data-invalid seen AND at least one reason among mv_missing/depth_missing/
    tag_stale/mv_stale/dim_mismatch
  * consumer holds >= 1 and recoveries >= 1
  * no consumer crash: "DEVICE_REMOVED" absent and "[own] Execute failed" count == 0
"""
import argparse
import re
import sys

REASONS = {
    0: "ok", 1: "mv_missing", 2: "depth_missing", 3: "mv_stale", 4: "depth_stale",
    5: "tag_stale", 6: "dim_mismatch", 7: "camera_invalid", 8: "enc_fail",
    9: "mv_zero_frozen", 10: "mv_frozen", 11: "output_degenerate",
    12: "execute_fail", 13: "colour_stale", 14: "camera_switch", 15: "colour_only",
}


def read_lines(path):
    try:
        with open(path, "r", encoding="utf-8", errors="ignore") as f:
            return f.read().splitlines()
    except OSError:
        return []


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--prod", default="")
    ap.add_argument("--prod-console", dest="prod_console", default="")
    ap.add_argument("--cons", default="")
    ap.add_argument("--allow-missing-reasons", action="store_true")
    args = ap.parse_args()

    prod = read_lines(args.prod) + read_lines(args.prod_console)
    cons = read_lines(args.cons)

    p_invalid_lines = [l for l in prod if "[fg-data] P: data invalid" in l]
    p_summary = [l for l in prod if "[fg-data] P: invalid_1s=" in l]
    p_total = 0
    for l in p_summary:
        m = re.search(r"invalid_total=(\d+)", l)
        if m:
            p_total = max(p_total, int(m.group(1)))
    reasons = set()
    for l in p_invalid_lines:
        m = re.search(r"reason=(\d+)", l)
        if m:
            reasons.add(REASONS.get(int(m.group(1)), m.group(1)))
        m2 = re.search(r"reason=([a-z_]+)", l)
        if m2:
            reasons.add(m2.group(1))
    for l in p_summary:
        m = re.search(r"reason=(\d+)", l)
        if m:
            m2 = re.search(r"reason=([a-z_]+)", l)
            reasons.add(m2.group(1) if m2 else REASONS.get(int(m.group(1)), m.group(1)))

    holds = [l for l in cons if "[fg-data] hold" in l]
    recs = [l for l in cons if "[fg-data] recovered" in l]
    c_lines = [l for l in cons if "[fg-data] C:" in l]
    max_hold_ms = 0
    for l in recs:
        m = re.search(r"ms=(\d+)", l)
        if m:
            max_hold_ms = max(max_hold_ms, int(m.group(1)))
    hold_reasons = set()
    for l in holds:
        m = re.search(r"reason=([a-z_]+)", l)
        if m:
            hold_reasons.add(m.group(1))

    dev_removed = sum(1 for l in cons if "DEVICE_REMOVED" in l)
    exec_fail = sum(1 for l in cons if "[own] Execute failed" in l)
    worker_restart = sum(1 for l in cons if "ring re-init" in l)

    print("=== FG data validity verify ===")
    print("producer: data_invalid_events=%d invalid_total=%d reasons=%s" % (
        len(p_invalid_lines), p_total, ",".join(sorted(reasons)) or "-"))
    print("consumer: holds=%d recoveries=%d max_hold_ms=%d hold_reasons=%s" % (
        len(holds), len(recs), max_hold_ms, ",".join(sorted(hold_reasons)) or "-"))
    print("consumer: c_lines=%d worker_restart=%d exec_fail=%d DEVICE_REMOVED=%d" % (
        len(c_lines), worker_restart, exec_fail, dev_removed))

    ok = True
    if not (p_invalid_lines or p_total > 0):
        print("[FAIL] producer data-invalid not observed (missing injection / validity disabled?)")
        ok = False
    want_reason = {"mv_missing", "depth_missing", "tag_stale", "mv_stale", "dim_mismatch"}
    if not args.allow_missing_reasons and not (reasons & want_reason):
        print("[FAIL] producer reasons missing (expect one of %s)" % sorted(want_reason))
        ok = False
    if len(holds) < 1:
        print("[FAIL] consumer [fg-data] hold not observed")
        ok = False
    if len(recs) < 1:
        print("[FAIL] consumer [fg-data] recovered not observed (DataHold1X recovery missing)")
        ok = False
    if exec_fail != 0 or dev_removed != 0:
        print("[FAIL] consumer exec_fail=%d DEVICE_REMOVED=%d" % (exec_fail, dev_removed))
        ok = False
    print("=== %s ===" % ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
