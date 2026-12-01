@echo off
rem ===========================================================================
rem  df_60 : E6 - kd=0 must DISABLE the per-frame estimate (the gate)
rem
rem  pframe is only valid when the game is actually being held back (the depth
rem  gate / latency budget makes the game's Present wait). With kd=0 the credit
rem  merely queues publications: the game's frame time is unchanged, so
rem  subtracting "wait" from the publish interval would OVERESTIMATE the free
rem  rate. The code therefore requires g_df_kernel_depth>0 or a budget.
rem
rem  This group is df_33 (depth 0) plus an 8 s probe. It must show the gate
rem  working, not a better estimate:
rem    K_f_free_frame_hz  0 for the whole run
rem    K_f_cap_src        never 4 (probe or median)
rem
rem  If K_f_free_frame_hz is nonzero here, the gate is wrong and every kd=0
rem  deployment would ride a made-up rate. That is a fail, not a regression.
rem
rem  Expect in the log:
rem    "df rate est: input=timestamp-span(16), probe=endpoint ..., pframe=on"
rem    (the flag is on, the GATE is what must keep it at 0)
rem  Expect in windows.jsonl:
rem    K_f_free_frame_hz = 0
rem    K_pending         4-6 (no depth bound) - this is not the depth group
rem ===========================================================================
call "%~dp0df__run.bat" "60_pframe_nokd" 50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --run-sec 120 --metrics-frames"
