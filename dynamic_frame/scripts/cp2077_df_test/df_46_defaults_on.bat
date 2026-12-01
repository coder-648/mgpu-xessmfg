@echo off
rem ===========================================================================
rem  df_46 : D1 - what the SHIPPING DEFAULTS would feel like
rem
rem  Why: six switches are still off by default (probe / kernel_depth /
rem  latency_budget / quality_min / beat_max / allow_1x) and queue=2. So a user
rem  who runs the exe with no arguments still gets "k frozen + 4-6 frames of
rem  backlog"; every accepted number in HANDOFF 9.8 is only reachable through a
rem  test script. This group is the candidate default SET, run in the SAME SPOT
rem  as df_33/df_36/df_37 so the comparison is a pure A/B:
rem
rem    --df-queue 1 --df-kernel-depth 2 --df-probe --df-probe-period-ms 8000
rem    (beat_max 0, quality_min 0, allow_1x off = keep the untested paths off)
rem
rem  This is df_36 (50 limiter, queue 1, depth 2, probe 30 s, 120 s) with ONE
rem  change: the calibration period 30000 -> 8000. Not a different pacer.
rem
rem  If this group matches df_36 within noise, then "turn the defaults on" is a
rem  pure defaults change (no algorithm change) and is safe to ship. If it does
rem  NOT match, the extra probes themselves cost something (they release the
rem  credit ~15x per run) and that cost has to be paid before any default moves.
rem
rem  Expect in the log:
rem    "df probe: calibration every 8000 ms + one extra on intent change"
rem    "df latency policy: kernel depth=2, 1x=disabled (k>=2 always), budget=off, f_q=off"
rem    "df k policy: smooth-first ..."
rem  Expect in the data (vs df_36: slip 1.19/s, hold3 99.3%, pending 2.03, 40.0 ms):
rem    K_k_switches   0-2
rem    M5_hold3       >= 98%
rem    M8_alt         <= 0.5
rem    K_pending      <= 2
rem    bp_timeout     0            <- must not grow: the probe releases pressure ~15x
rem    T3_p50         ~40 ms
rem
rem  Invalid: probe period line missing, or fewer than ~13 "window closed, free="
rem  lines in 120 s (8 s period -> ~15).
rem ===========================================================================
call "%~dp0df__run.bat" "46_defaults_on" 50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --run-sec 120 --metrics-frames"
