@echo off
rem ===========================================================================
rem  df_29 : LATENCY - ready queue 1 instead of 2
rem
rem  Control-plane audit 2026-11-28: the latency we actually carry is dominated by the
rem  input backlog, not by the credit. Measured in df_25: K_pending = 4-5 input frames
rem  (~80-125 ms at 40-50 fps), while queue_target was 2. The producer paces with a
rem  token bucket at C/k (producer.cpp:5112), so it never holds pending at the target -
rem  the depth is whatever the surplus leaves behind.
rem
rem  This group is df_25 with ONE extra flag: --df-queue 1.
rem
rem  Judge by data (compare with df_25):
rem    K_pending          4-5 -> 1-2 is the win we are looking for
rem    M5_hold3 / M8_alt  if the tighter queue costs cadence it shows up here
rem    df_bp_timeout      must stay flat (a rising timeout means we starve the presenter)
rem  If pending drops and hold3 stays >=97%, latency is free money and --df-queue 1
rem  becomes the default. If hold3 collapses, we have measured the real exchange rate
rem  between latency and smoothness - which nothing has quantified so far.
rem ===========================================================================
call "%~dp0df__run.bat" "29_queue1" 50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 30000 --df-queue 1 --run-sec 120"
