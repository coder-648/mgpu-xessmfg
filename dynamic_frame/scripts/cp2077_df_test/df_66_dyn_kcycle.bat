@echo off
rem ===========================================================================
rem  df_66 : R13-B - the SAME dynamic scene, with forced k cycling
rem
rem  df_65 is the baseline (normal policy) on this scene. This group is identical
rem  except for one dev flag:
rem      --df-force-k-cycle 3,4,4000
rem  which flips k between 3 and 4 every 4 s (not adjudicated). The purpose is to
rem  have switches happen at the SAME rate as the scene, so the pair
rem      alt_66(t) - alt_65(t)
rem  isolates the switch cost from the scene change (difference-in-differences).
rem
rem  WHY 3<->4: at a 50 limiter only k=3 (needs 40 fps) and k=4 (needs 30 fps) can be
rem  fed; k=2 needs 60 fps, so a 2<->3 cycle would spend half its time structurally
rem  under-fed and the difference would measure "wrong k", not the switch.
rem
rem  Why not a constant-rate run (df_64): constant rate identifies the three
rem  model parameters (call_us / degrade / phase) with no confound, but the cost
rem  may well depend on the dynamic regime itself (pending, in-flight frames,
rem  phase). The pair above measures it in the regime we care about; df_64 stays
rem  as an optional clean-instrument baseline.
rem
rem  THE WALK: exactly as df_65 (0-60 drive, 60-120 fight, 120-180 drive),
rem  same save, same route, limiter 50. Probe 2 s.
rem
rem  Expect in the log:
rem    "df k-cycle: forcing k 3<->4 every 4000 ms (dev, measures switch cost)"
rem  Expect in the data:
rem    many k_switch, with I_game_ms matching df_65 second-by-second
rem    K_interp_call_us  (the call's own cost)
rem    first_clean       (batches to settle after each forced switch)
rem
rem  Invalid: no "df k-cycle" line, route differs from df_65, or limiter moved.
rem ===========================================================================
call "%~dp0df__run.bat" "66_dyn_kcycle" 50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 2000 --df-force-k-cycle 3,4,4000 --df-trace --run-sec 180 --metrics-frames"
