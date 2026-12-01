@echo off
rem ===========================================================================
rem  df_55 : R11 A/B - the OLD estimator on purpose (0.1.10 makes span default)
rem
rem  Why: v0.1.10 replaces two estimators:
rem    * probe:  dpub / 350ms           -> dpub / (t_last - t_first)   [QPC us]
rem    * input:  16-point median of 1ms -> (n-1) / span of timestamps
rem  Both old ones were quantised coarser than the 2<->3 dead zone (0.60 Hz):
rem  the probe reads 19 or 20 publications per 350 ms = 54.3 / 57.1 Hz, and
rem  frame_qpc_ms is 1 ms so 55 fps reads as 18 or 19 ms.
rem
rem  This group is df_36 with TWO extra flags: --df-rate-est median --df-no-pframe
rem  (i.e. exactly the 0.1.9 behaviour), so the pair df_36 / df_55 is a clean
rem  A/B on the same spot. Run them back to back, in the same place.
rem
rem  Expect in the log:
rem    "df rate est: input=median-16, probe=endpoint (span-anchored, 1 us qpc), pframe=off"
rem    (df_36 will say input=timestamp-span(16) ... pframe=on (depth-gated))
rem  What to compare (same spot, same length):
rem    K_k_switches     0.1.9 behaviour is the noisier one
rem    K_probe_free_hz  look at the VALUES: 54.29 / 57.14 style steps = old,
rem                     smooth values around 55 = new
rem    K_f_cap_hz       the source stays 2 ("median") either way; the number is
rem                     now a span estimate, so it stops jumping 52.6 <-> 55.6
rem    M5_hold3 / M8_alt / slip  the point of the change
rem
rem  Invalid: the startup line does not say "input=median-16".
rem ===========================================================================
call "%~dp0df__run.bat" "55_median_est" 50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-rate-est median --df-no-pframe --run-sec 120 --metrics-frames"
