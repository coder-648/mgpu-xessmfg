@echo off
rem ===========================================================================
rem  df_06 : C-target (C4), game limited to 60 fps
rem
rem  Starts at 3x (--interp-start 2): measured, at 2x this consumer cannot sustain
rem  60 inputs/s at 4K (Present 15 ms -> total 18.8 ms > 16.7 ms tick), so the
rem  credit holds the input at ~32 fps and the output would be only ~65 fps for
rem  the first 3 s. At 3x the output is 120 from the first frame (input 60 -> 40).
rem
rem  With --df-probe the controller measures the FREE rate (credit released for
rem  600 ms, counted from the producer's publication counter) and drops to k=2
rem  only when the consumer has >=40% headroom at the 16.7 ms tick:
rem    set DF_EXTRA=--df-probe
rem
rem  Expected: k=3 (was 3), tick 25.000 ms, input ~40, show=120.
rem ===========================================================================
call "%~dp0df__run.bat" "06_60_c4" 60 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --run-sec 120"
