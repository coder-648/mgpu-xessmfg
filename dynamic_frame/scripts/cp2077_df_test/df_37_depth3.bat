@echo off
rem ===========================================================================
rem  df_37 : phase A, depth 3 - the exchange curve between latency and cadence
rem
rem  Why: our credit is a token bucket at rate C/k. It guarantees the average rate but
rem  allows a 4-6 frame backlog, measured as K_pending 4-6 = 100-150 ms of input
rem  latency (round 5, T1 estimated 174 ms) - the single largest latency item.
rem  AMD's FI swapchain pins the app's lead to ONE frame by making Present wait for the
rem  previous frame's interpolation:
rem    "To minimize input latency, the present call ... will wait for the previous
rem     frame's interpolation and UI composition to be finished."
rem  This group adds the same structural bound to our producer: pending >= N means the
rem  game's Present waits for the consumer instead of queueing ahead.
rem
rem  This is df_33 (the baseline) with ONE extra flag: --df-kernel-depth 3.
rem
rem  Expect in the log:  "df: kernel depth 3 active (pending now N) - Present waits for
rem                       the consumer instead of queueing ahead (stage A, latency)"
rem  Expect in the data (compare with df_33):
rem    K_pending   4-6  ->  <= 3        <- between baseline and depth 2
rem    hold3       >= 97% (must not drop)
rem    alt/1k      <= 50  (must not rise)
rem    df_bp_timeout       must stay flat (a rising timeout means we starve the presenter)
rem  If hold3 drops, the tighter queue is costing cadence and the depth needs to be 3.
rem ===========================================================================
call "%~dp0df__run.bat" "37_depth3" 50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 3 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 30000 --run-sec 120 --metrics-frames"
