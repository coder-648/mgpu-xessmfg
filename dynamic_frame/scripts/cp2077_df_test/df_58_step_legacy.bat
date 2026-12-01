@echo off
rem ===========================================================================
rem  df_58 : E4 - the 60->30->60 step with the 0.1.9 estimator (A/B of df_38)
rem
rem  df_38 is the same step on the new estimators. This group is the old side:
rem    --df-rate-est median --df-no-pframe
rem  The step is where the estimator matters most: with a stale f_cap the
rem  controller keeps k=2 while the game is at 30 (output 60/120 = half a
rem  display), and only a probe (up to 8 s later) or the median can correct it.
rem  In the sandbox the pframe path cut the wrong-k time from 11.7% to 3.3%.
rem
rem  Run it exactly like df_38: 0-60 s at 60, ~60 s set 30, ~130 s set 60.
rem
rem  Expect in the log:
rem    "df rate est: input=median-16, probe=endpoint ..., pframe=off"
rem    two "df solve:" steps and no "did not earn it"
rem  Compare with df_38 (same steps, new estimators):
rem    time-to-correct after each limiter change  (fewer seconds is the win)
rem    K_k_switches                              (should not be higher)
rem    M5_hold2 share while at 60                (higher is better)
rem    df_smooth slip/s per k segment
rem
rem  Invalid: startup line missing "median-16", or the limiter was not changed
rem  at ~60 s / ~130 s (then there is no step to measure).
rem ===========================================================================
call "%~dp0df__run.bat" "58_step_legacy" 60 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-rate-est median --df-no-pframe --run-sec 200 --metrics-frames"
