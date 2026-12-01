@echo off
rem ===========================================================================
rem  df_03 : C-target (C4), game limited to 30 fps  -> expect k=4 (30x4)
rem
rem  Capacity is unlocked to 4x (--interp 3) and it starts at 3x
rem  (--interp-start 2). Measured 2026-11-27 07:46 on this machine: starting at
rem  2x gave only ~65 fps for the first 3 s, because at a 16.7 ms tick Present
rem  itself grew to 15 ms (total 18.8 ms > tick) -> the credit held the input at
rem  ~32 fps. Starting at 3x gives 120 fps from the first frame; the controller
rem  steps up to 4x at the first 1 s decision (90 < 95% of 120).
rem
rem  Expected in the log:
rem    df C-target: f~=30 -> k=4 (was 3 ...)
rem    C2.1 presenter: tick -> 33.333 ms (4x, 4.00 vblanks)
rem ===========================================================================
call "%~dp0df__run.bat" "03_30_c4" 30 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --run-sec 120"
