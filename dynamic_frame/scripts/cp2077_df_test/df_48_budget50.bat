@echo off
rem ===========================================================================
rem  df_48 : D3 - the aggressive end of the latency budget (kd=1)
rem
rem  Same test as df_47 with budget 50:
rem    floor((50 - 25) / 20) = 1
rem  so the producer is allowed only ONE input frame of lead. That is the lowest
rem  latency this architecture can have while still interpolating, and the price
rem  is paid in cadence: with no backlog to hide jitter, the presenter has to
rem  either starve (bp_timeout) or slip.
rem
rem  This is df_47 with ONE change: budget 70 -> 50.
rem
rem  Expect in the log:
rem    "df latency policy: ... budget=50 ..."
rem    "df state: ... kd=1 ..."
rem  Expect in the data:
rem    T3_p50        lower than df_47 (the win, quantify it in ms)
rem    K_pending     1
rem    M5_hold3      may drop    <- the cost
rem    bp_timeout    MUST stay 0 <- if it grows, the presenter starved and kd=1
rem                  is too tight for this scene (do not ship it)
rem
rem  Read df_47 vs df_48 vs df_36 as the latency/smoothness curve at fixed k=3.
rem  The accepted point (depth 2) should sit in the middle; if kd=1 is free
rem  (hold3 unchanged, timeout 0) then the default depth should be 1, not 2.
rem ===========================================================================
call "%~dp0df__run.bat" "48_budget50" 50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-latency-budget-ms 50 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --run-sec 120 --metrics-frames"
