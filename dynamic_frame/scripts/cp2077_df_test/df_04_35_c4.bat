@echo off
rem ===========================================================================
rem  df_04 : C-target (C4), game limited to 35 fps -> expect k=4, input pulled
rem          toward 30 fps by the Present credit.
rem
rem  This is the interesting 30-40 band: C/f = 3.43 -> k=4, input_target=30,
rem  so backpressure has to take 35 fps down to ~30.
rem
rem  Expected: df C-target ... k=4, credit wait active, df_bp_timeout low,
rem  presenter tick 33.333 ms, output ~120 fps.
rem ===========================================================================
call "%~dp0df__run.bat" "04_35_c4" 35 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --run-sec 120"
