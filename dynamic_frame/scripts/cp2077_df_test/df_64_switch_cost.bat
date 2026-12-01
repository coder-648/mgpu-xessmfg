@echo off
rem ===========================================================================
rem  df_64 : R13 - SWITCH COST at a CONSTANT rate (dev flag, measures the cut)
rem
rem  Why this group exists: in V6/V7 every k change happened together with a
rem  limiter step, so "alt within +-2 s of a switch" also contains the scene
rem  change. replay_gate.py correctly refused to score G2a on that data
rem  (2 of 5 switches "valid", and they still straddled a step).
rem
rem  So force the k changes instead of waiting for them:
rem      --df-force-k-cycle 3,4,4000     (dev-only, see 040_cadence.inc)
rem  The in-game limiter stays at 50 the whole time, so the SCENE does not change;
rem  what changes is our own throttle (k=3 -> 40 content, k=4 -> 30 content) - that
rem  is exactly the switch we want to measure. k flips 3<->4 every 4 s -> ~22 cuts.
rem
rem  WHY 3<->4 AND NOT 2<->3: at a 50 limiter only k=3 (needs 40 fps) and k=4
rem  (needs 30 fps) can be FED. k=2 needs 60 fps, so half of a 2<->3 cycle would be
rem  structurally under-fed and the A/B difference would measure "wrong k", not the
rem  switch. (At a 60 limiter 2<->3 is fine; at 50 use 3<->4.)
rem  at a constant rate. That is the calibration set for the switch model
rem  (timeline.py) and for T1 (quiesce / boundary / swing batch).
rem
rem  THE RATE IS DELIBERATELY 50, not 60: at 50 the game itself can feed either
rem  k=2 (60 target) or k=3 (40 target) without changing its own speed, so the
rem  only thing that moves is OUR throttle. Do not change the limiter.
rem
rem  Expect in the log:
rem    "df k-cycle: forcing k 3<->4 every 4000 ms (dev, measures switch cost)"
rem    "df judge: ... not adjudicated (constraint, not a rate decision)"  <- ok
rem  Expect in the data (df_switch.py):
rem    many k_switch, all with I_game_ms within +-10% -> G2a becomes valid
rem    K_interp_call_us: the actual cost of SetNumInterpolatedFrames
rem    first_clean: how many batches the new cadence takes to settle
rem
rem  Invalid: no "df k-cycle" line, or the in-game limiter is not 50 (then the
rem  game's own rate moves and the whole point is lost).
rem ===========================================================================
call "%~dp0df__run.bat" "64_switch_cost" 50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-force-k-cycle 3,4,4000 --df-trace --run-sec 180 --metrics-frames"
