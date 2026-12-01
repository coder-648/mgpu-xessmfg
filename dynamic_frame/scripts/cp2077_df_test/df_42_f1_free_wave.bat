@echo off
rem ===========================================================================
rem  df_42 : F1 - the controller under a VARYING frame rate, no external limiter
rem
rem  Why this group exists: every accepted result so far (T2 = 50 limiter + depth 2)
rem  was measured on a FLAT frame rate, and the controller only sees a single
rem  350 ms probe every period. With --df-probe-period-ms 30000 that is one sample
rem  per 30 s, so a rate that swings 45 <-> 60 between probes is invisible - the
rem  controller keeps one k and the output simply slips more.
rem
rem  This is F1: the FREE-rate side. Leave the in-game limiter OFF (unlimited) so the
rem  render card's own scene load becomes the rate, then drive / fight / drive again.
rem  We are still the limiter whenever R/k < f_free (that is what S2 means), so the
rem  probe is measuring exactly "what would the game do if we got out of the way".
rem
rem  Only ONE variable changes against df_36 (the depth-2 baseline):
rem    --df-probe-period-ms 30000  ->  8000
rem  Everything else (queue 1, depth 2, 4x capacity, up-target render) is the
rem  accepted T2 configuration, so any delta is the observation bandwidth, not a
rem  different pacer.
rem
rem  The probe TTL is period + 15 s, so 8 s sampling means f_cap stays "fresh"
rem  almost always and the decision rides the probe instead of the median.
rem
rem  Expect in the log:
rem    "df probe: calibration every 8000 ms"        (startup line - proof of the period)
rem    "df probe: window closed, free=NN.NN fps"    ~20-22 samples over 180 s
rem    "df state: f_cap=... (probe) ..."            src stays "probe", not "median"
rem  Expect in the data (see docs/RUN_PLAN_ROUND9_2026-11-28.md for the criteria):
rem    K_probe_free_hz   spread max/min > 1.3  => the scenario IS varying (input check)
rem    K_k_switches      <= 0.2/s              => it is NOT chasing the wave
rem    slip/s            <= 3/s                => cadence survives the wave
rem
rem  Invalid run (do not analyse it):
rem    * no "df probe:" lines at all        -> --df-probe did not stick
rem    * "applied maxInterpolatedFrames (capacity) = 3 -> up to 4x" absent -> k is
rem      capped at 2 and half the dead-zone logic never runs
rem    * I_dup_ratio > 0.5 (colour capture duplicating, see the log WARNING)
rem
rem  Stop early with Ctrl+Alt+End; the log and the metrics are kept.
rem ===========================================================================
call "%~dp0df__run.bat" "42_f1_free_wave" "?" "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --run-sec 180 --metrics-frames"
