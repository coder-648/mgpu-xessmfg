@echo off
rem ===========================================================================
rem  df_43 : F2 - the same wave, but WITH a 50 fps limiter (the accepted T2 setup)
rem
rem  F1 (df_42) asks "does the probe see a real wave when the game runs free".
rem  F2 asks the other half: "when the game ALSO sits behind a 50 fps limiter, does
rem  the controller stay calm" - i.e. the wave arrives while we are already the
rem  limiter (S2), which is the state every accepted number was measured in.
rem
rem  This is df_36 (T2 = 50 limiter, queue 1, depth 2) with ONE change:
rem    --df-probe-period-ms 30000  ->  8000
rem  plus 180 s instead of 120 s (a wave needs a time scale; 120 s only holds one
rem  or two scene changes).
rem
rem  Run it in the SAME place and with the SAME movement plan as df_42:
rem    0-60 s   driving in the city (medium load)
rem    60-120 s combat / crowd (heavy, the rate dips)
rem    120-180 s back to driving (rate recovers)
rem  The two groups are only comparable if the scenario is the same - the frame
rem  rate differs because of the limiter, not because of the walk.
rem
rem  Expect in the log:
rem    "df probe: calibration every 8000 ms"
rem    "df state: f_cap=... (probe) ..." with f_cap wandering inside 45-60
rem    at most a couple of "df solve:" lines, and NO "df judge: ... did not earn it"
rem  Expect in the data:
rem    K_k_switches  <= 0.2/s      the dead zone must absorb the wave
rem    slip/s        <= 3/s
rem    K_pending     stays <= 2    depth 2 is still holding
rem    df_bp_timeout 0             a rising number means the probe period is too short
rem                                 for the producer (it releases pressure ~20x per run)
rem
rem  The two failure modes this group is designed to expose (both are WRITTEN DOWN
rem  in docs/RUN_PLAN_ROUND9_2026-11-28.md, so the analysis does not start from zero):
rem    1) the probe lands on a hitch -> f_cap reads ~5.7 -> k jumps to kmax -> 1.5 s
rem       later "k_revert". Signature: k_revert + "suspicious, retrying" in pairs.
rem    2) the dead zone (58.2 / 58.8 at R=120) sits in the MIDDLE of a 45-60 wave ->
rem       k crosses it every 1-2 s. Signature: k_switch events at that rate.
rem
rem  Invalid run: same three checks as df_42.
rem ===========================================================================
call "%~dp0df__run.bat" "43_f2_capped_wave" 50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --run-sec 180 --metrics-frames"
