@echo off
rem ===========================================================================
rem  df_30 : the 2x-freeze fix - can the controller climb back out of k=2?
rem
rem  Bug found in the control-plane audit (2026-11-28), fixed in this build:
rem    the probe used to open only at k > 2, so once a calibration dropped k to 2 a
rem    heavier scene could never be noticed: no probe -> the probe expires after 45 s
rem    -> the decision falls back to the median branch -> there `we_limit` is always
rem    true (because pending sits at 4-5 while queue_target is 2) -> k can never rise.
rem    The condition is now k >= 2 (at 2x we are not the limiter, so the window
rem    measures the game's real rate - exactly what the decision needs).
rem
rem  HOW TO RUN (order matters):
rem    1. in-game fps limiter = 60  -> the controller settles on k=2 (ceil(120/60))
rem    2. press a key here to start
rem    3. at ~60 s change the limiter to 45 and change NOTHING else
rem       (45 fps needs k=3: ceil(120/45)=3, so the controller must climb)
rem    4. let it run to the end (150 s total)
rem
rem  The probe period is 15 s here (not 30) so the reaction is visible inside a
rem  150 s run: after the change, at most 15 s + 2 decisions.
rem
rem  PASS in the log:
rem    "df probe: window closed, free=44.xx fps"        after the change (free ~ 45)
rem    "df C-target: ... -> k=3 (was 2)"                 within ~20 s of the change
rem    K_k_switches = 2 (startup k=2 + the rise), F_xn goes 2.00 -> 3.00
rem  FAIL: probes keep firing but k stays 2, or no probe at all after the change.
rem ===========================================================================
call "%~dp0df__run.bat" "30_step_60to45" 60 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 15000 --df-beat-max 25 --run-sec 150"
