@echo off
rem ===========================================================================
rem  df_25 : probe as a CALIBRATION - p95 capacity + free rate written to metrics
rem
rem  Build under test: 2026-11-28 (clean-slate steps 1a / 1b)
rem    1a  c_in now has a p95 pair: R6_c_in_p95_ms / R7_f_cap_p05_hz (plus
rem        R1_gpu_3d_p95). The decision model uses the p95 side:
rem            L_r = c_in_p95 * f_render / 1000 <= 1
rem        acceptance: R6_c_in_p95_ms / R6_c_in_ms <= 1.15
rem    1b  the free-rate probe is a calibration now, not a heart-beat: every 30 s
rem        (--df-probe-period-ms) plus one extra on an intent change. It opens at
rem        k >= 2 (2026-11-28: at 2x we are NOT the limiter, so the window measures
rem        the game's real rate - and allowing it there stops the controller from
rem        freezing at 2x once a calibration has dropped it there).
rem        acceptance: K_probe_free_hz > 0 and equal to the log's
rem        "probe: window closed, free=... fps" within 0.1, 3-4 probes in 120 s
rem
rem  CHECK THIS FIRST - the group is INVALID if it is not true:
rem    the log must say   applied maxInterpolatedFrames (capacity) = 3 -> up to 4x
rem    and                df cap: provider max=4x ... -> kmax=4x
rem  Without --unlock-mfg the DLL reports capacity 2x, the controller clamps k to 2,
rem  "cur > 2" is never true and the probe can never open. Measured 2026-11-28
rem  06:06 (a run without the unlock): capacity 2, k=2, K_probe_free_hz=0, and the
rem  output showed exactly what 2x cannot do at a 50 fps limiter -
rem  T=20.28 ms (2.43 vblanks), hold 2vb 55.5% / 3vb 40.8%, alt 749/1k.
rem  If you see that split, the run is a negative control, not a failed build.
rem
rem  Why a 50 fps limiter: at 3x our input target is 40 fps, so the game outruns it
rem  and the credit pins (that is what makes a probe legal), and ceil(120/50) = 3
rem  keeps k=3 so the calibration repeats every 30 s.
rem    60 limiter: ceil(120/60)=2 -> the first calibration drops k to 2 and no
rem                probe opens again (one sample, no cadence)
rem    30 limiter: the game's own limiter is the binding constraint, the credit
rem                never pins, the probe never fires (why df_20/21/22 show 0)
rem
rem  NOTE the flag semantics: --interp-start M takes an INTERPOLATED-frame count, so
rem  M=2 means (2+1)x = 3x. M=3 would start at 4x and cost one extra 4->3 switch
rem  (acceptable, but the 06:17 run showed it is a needless transition).
rem
rem  What to look for:
rem    windows.jsonl  R12_rs_samples > 0 and R6_c_in_p95_ms in every window
rem                   K_probe_free_hz ~ 45-52 somewhere
rem                   K_k_switches <= 2 (k should stay 3: ceil(120/50) = 3)
rem    consumer log   "df probe: calibration every 30000 ms ..." at startup
rem                   "df probe: releasing backpressure for 350 ms (... trigger=
rem                   calibration|intent-changed, period=30000 ms)" ~every 30 s
rem                   each followed by "df probe: window closed, free=NN fps
rem                   over ~350000 us"
rem
rem  Why 30 s and not 8 s: every probe releases the credit for 350 ms and the
rem  publisher runs ~20 fps ahead of us inside it; at 8 s the run produced
rem  17 gaps/1k. f_cpu is a scene-level quantity (DF_SOLVER_REPLAY 4.2).
rem
rem  How to run:
rem    1. in-game fps limiter = 50, stand where the picture moves (not a menu)
rem    2. double-click this file; it exits by itself after 120 s
rem    3. hand back metrics\<stamp> + logs\<label>_*.log (df_99_collect packs both)
rem ===========================================================================
call "%~dp0df__run.bat" "25_probe_calib" 50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 30000 --run-sec 120"
