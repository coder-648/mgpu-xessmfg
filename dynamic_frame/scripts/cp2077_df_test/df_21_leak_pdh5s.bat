@echo off
rem ===========================================================================
rem  df_21 : host-memory leak bisection - GROUP B (PDH sampling reduced to 1/20)
rem
rem  The ONLY difference from df_20 is --rs-pdh-ms 5000 (default 250 ms):
rem  that drops PdhGetFormattedCounterArrayW from 4/s to 0.2/s. Same args,
rem  same limiter, same duration, so the two runs are directly comparable.
rem
rem  Read the "== leak check ==" table printed by
rem      python dynamic_frame\scripts\analyze_windows.py "<metrics>\<stamp>"
rem  and compare the "our RSS" row with df_20:
rem      ~1/20 of group A  -> PDH array formatting is the leak
rem      same as group A   -> not PDH
rem      in between        -> both
rem
rem  Also watch P_throttle: if this group keeps it below 1 ms for the whole
rem  120 s (group A jumps to 17 ms at RSS ~500 MB), the stall is driven by the
rem  same leak.
rem ===========================================================================
call "%~dp0df__run.bat" "21_leak_pdh5s" 30 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --run-sec 120 --rs-pdh-ms 5000"
