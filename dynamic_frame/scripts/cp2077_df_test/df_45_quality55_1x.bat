@echo off
rem ===========================================================================
rem  df_45 : Q2 - the same quality ladder WITH 1x allowed (L2 can really fire)
rem
rem  df_44 proves what the ladder does when k=1 is illegal (L2 -> clamped to 2).
rem  This group is the same scene with the one flag that makes L2 meaningful:
rem    --df-quality-min 55 --df-allow-1x
rem
rem  Expected: in calm driving the ladder says L1 and k stays 3; when the motion
rem  histogram crosses 2% fast samples it says L2 and the consumer turns frame
rem  generation OFF. That is the only way to see whether "no interpolation" is
rem  actually better looking than "interpolating 40 fps content", which is the
rem  whole point of f_q.
rem
rem  Expect in the log:
rem    "df latency policy: ... 1x=allowed ... f_q=55.000000"
rem    "df ladder: L1 ..." and/or "df ladder: L2 ..."
rem    "df 1x: frame generation OFF (SetEnabled -> SUCCESS (0)); C=120, f=120.00"
rem    "df 1x: frame generation ON  (SetEnabled -> SUCCESS (1))"   <- when it returns
rem  Expect in the data:
rem    K_fg_off    0 in L1 stretches, 1 in L2 stretches
rem    F_xn        equals k (1.00 in L2, 3.00 in L1)
rem    M5_hold*    single bucket per stretch (1vb while 1x, 3vb while 3x)
rem    tick        switches between 8.333 ms (1vb) and 25.0 ms (3vb)
rem
rem  THE ACCEPTANCE NUMBER is the toggle count, not the picture: every
rem  SetEnabled() resets XeFG's history, so more than ~2 toggles per minute is
rem  visually worse than either state. Count "df 1x:" lines in the log.
rem  R14 (0.1.17, Q2) measured 45 toggles in 180 s = 15/min because L2 only
rem  looked at "the last window was >2% fast" (ROUND14 sec. 3, defect 2).
rem  v0.1.18 adds dwell: enter after >=1 s of continuous fast motion AND >=3 s
rem  since the last change; leave only after >=3 s of continuous non-fast
rem  motion; in and out each lock 3 s (shortest round trip ~7 s). This is a
rem  separate state from D10's f_cap hysteresis (1.05R / 0.95R) - the ladder
rem  still sets k=1 directly, it just cannot chatter.
rem
rem  Expect in the log (both lines, in this order, when it happens):
rem    "df ladder: L2 - f=... and motion is high (...% fast for >=1 s) ..."
rem    "df ladder: L2 exit - motion stayed low for 3 s, back to k=3
rem     (re-entry locked 3 s)"
rem
rem  Invalid: no "df 1x:" line at all (L2 never fired -> move the camera more),
rem  or F_xn disagrees with the applied k (the 1x path is broken, not the ladder).
rem ===========================================================================
call "%~dp0df__run.bat" "45_quality55_1x" 50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-quality-min 55 --df-allow-1x --df-trace --run-sec 180 --metrics-frames"
