@echo off
rem ===========================================================================
rem  df_01 : baseline, FIXED 3x, game limited to 40 fps  (C2.1 + C3 only)
rem
rem  Expected in the log:
rem    df-v1: session 0x... queue_target=2 policy=0 target_out=120
rem    C2.1 presenter: fixed tick 25.000 ms (3x, 3.00 vblanks)
rem    pair: exact ~= total, no_slot ~ 0
rem    presented per report ~= 3 per accepted input frame
rem  There must be NO "df: Present credit timeout" line here: at 40 fps the
rem  consumer can keep up, so backpressure should stay idle.
rem ===========================================================================
call "%~dp0df__run.bat" "01_40_3x" 40 "--mode 3x --interp 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --run-sec 120"
