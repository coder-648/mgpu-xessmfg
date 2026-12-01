@echo off
rem ===========================================================================
rem  df_39 : v3.2 - a step that really crosses a k boundary (60 -> 40)
rem
rem  Why not df_30 (60 -> 45): 45 fps needs k=3, and by the time the limiter is
rem  changed the controller is already at 3 - round 6 measured that as a no-op.
rem  40 fps needs k=4 (both ceil(120/40)=3 with a 0.5 margin and the measured
rem  24.6..25 median push it to 4), so the change must show up as k 3 -> 4.
rem
rem  v3.2 also fixes two things this run is the acceptance for:
rem    A14  the judge no longer files the revert itself as a new hypothesis, and
rem         it is off entirely in S3 / --df-force-1x.
rem    A15  gpu_p95 can only clamp an existing f_cap - at startup f_cap is
rem         unknown, so the controller holds k and waits for the first probe
rem         (log: "df state: f_cap=0.00 (none) k=3") instead of guessing k=2.
rem
rem  HOW TO RUN:
rem    1. in-game fps limiter = 60, wait for k=2
rem    2. press a key here to start
rem    3. at ~60 s change the limiter to 40 and change NOTHING else
rem    4. let it run to the end (150 s total)
rem
rem  NOTE (2026-11-28): 40.00 fps makes ceil(120/40) = 3 exactly, so the closed form
rem  already says 3 and the dead zone is NOT exercised. If you want to see the
rem  band actually HOLD, set the limiter to 39 instead: 3*39 = 117 >= 0.97*120,
rem  so k must stay 3 while the log shows "k=3 closed=4". (The 18:06 run
rem  measured 39.84 by luck and produced exactly that line, but before A7.)
rem
rem  PASS:
rem    no k_switch before the first probe (A15)
rem    after the change: "df solve: ... -> k=4" within one probe period (15 s)
rem    no "df judge: ... did not earn it" / no k_revert
rem    df mode: = S2 capped-us while the limiter is in charge
rem ===========================================================================
call "%~dp0df__run.bat" "39_step_60to40" 60 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 15000 --run-sec 150"
