@echo off
rem ===========================================================================
rem  df_47 : D2 - the LATENCY BUDGET solves the depth (kd=2) instead of a constant
rem
rem  Why: --df-kernel-depth 2 is a hand-picked constant. v3 added
rem  --df-latency-budget-ms N, which reverse-solves the depth every tick:
rem
rem    tick_ms = k * vblank                  (k=3, R=120 -> 25.0 ms)
rem    in_ms   = 1000 / f_cap                (f_cap=50 -> 20.0 ms)
rem    Q_max   = clamp(floor((budget - tick_ms) / in_ms), 1, 4)
rem
rem  budget 70 -> floor((70-25)/20) = 2, i.e. the same depth as the accepted
rem  configuration, but derived from a user-facing number ("I want ~70 ms")
rem  instead of an internal one. This group checks the derivation, not a new win.
rem
rem  This is df_36 with ONE change: --df-kernel-depth 2 becomes
rem  --df-latency-budget-ms 70 (probe 8 s so f_cap is fresh and the arithmetic
rem  above is the one actually used).
rem
rem  Expect in the log:
rem    "df latency policy: kernel depth=off, 1x=disabled (k>=2 always), budget=70, f_q=off"
rem    "df state: ... kd=2 ..."                       <- the derived depth
rem  Expect in the data (vs df_36): identical within noise
rem    K_pending   ~2      (budget did what the manual constant did)
rem    M5_hold3    >= 98%
rem    T3_p50      ~40 ms
rem    bp_timeout  0
rem
rem  If kd reads 1 instead of 2, f_cap was not ~50 (the median branch was used)
rem  -> check "df state:" for (probe) vs (median) before blaming the budget math.
rem ===========================================================================
call "%~dp0df__run.bat" "47_budget70" 50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-latency-budget-ms 70 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --run-sec 120 --metrics-frames"
