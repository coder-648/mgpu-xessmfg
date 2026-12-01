@echo off
rem ===========================================================================
rem  df_44 : Q1 - the QUALITY LADDER, first time it is ever run
rem
rem  Why: --df-quality-min was added in v3 but no script has ever passed it, so
rem  L1/L2 are paper only (HANDOFF 9.8, open item 2). This group is the first
rem  real run: at a 50 fps limiter k=3 gives f=R/k=40 Hz, and f_q=55 is above it,
rem  so the ladder MUST fire on every decision.
rem
rem  This is df_36 (T2: 50 limiter, queue 1, depth 2) with ONE extra flag:
rem    --df-quality-min 55
rem  Seeded with --df-probe --df-probe-period-ms 8000 so f_cap is always fresh
rem  (a stale f_cap would make "k=3" itself unreliable and the test unreadable).
rem
rem  What L1/L2 mean (160_main.inc, v3 block 5):
rem    L1  motion is LOW  -> keep k  (cadence wins; artifacts are invisible when still)
rem    L2  motion is HIGH -> k=1, i.e. turn frame generation OFF (SetEnabled(0))
rem  Motion energy is V4_mv_b*: the share of samples in buckets 5-7 > 2% = "high".
rem
rem  WHAT THIS GROUP ANSWERS (R14 -> R15): L2 wants k=1, but k=1 is only legal
rem  with --df-allow-1x. R14 (0.1.17, Q1) showed the ladder chose 1 and the clamp
rem  `k<2 && !allow_1x -> 2` turned it into 2 = "2x of 30 fps" - hold3 fell from
rem  98% to 15.7% (ROUND14 sec. 3, defect 1).
rem  v0.1.18 skips the WHOLE ladder when 1x is not allowed, because without
rem  --df-allow-1x this ladder has no legal endpoint.
rem
rem  Expected outcomes now:
rem    a) one "df ladder: skipped (1x not allowed)" line, k stays 3   <- PASS
rem    b) an "L2" line and k becomes 2                               <- REGRESSION
rem    c) no "df ladder:" line at all                                 <- not wired
rem
rem  Expect in the log:
rem    "df latency policy: kernel depth=2, 1x=disabled (k>=2 always), budget=off, f_q=55.000000"
rem    "df ladder: skipped (1x not allowed) - f=40.0 < f_q=55.0, motion X% fast,
rem     but k=1 would be clamped back to 2; keeping k=3"
rem  Expect in the data (180 s, same walk as df_42/df_43):
rem    K_fg_off    MUST stay 0 (FG is never allowed off in this group)
rem    F_xn        MUST stay 3.00 (k=3) - re-asserted by df_switch/df_wave ("0 switches")
rem    M5_hold3    >= 98% while k=3
rem
rem  Invalid: no "f_q=55" in the startup line, or no "df ladder:" line at all
rem  (then f never went below f_q and the scenario/limiter is wrong), or any
rem  K_k_switches increase during the run (the ladder moved k).
rem ===========================================================================
call "%~dp0df__run.bat" "44_quality55" 50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-quality-min 55 --df-trace --run-sec 180 --metrics-frames"
