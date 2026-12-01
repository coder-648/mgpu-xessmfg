@echo off
rem ===========================================================================
rem  df_05 : C-target (C4), game limited to 45 fps -> expect k=3, input pulled
rem          toward 40 fps.
rem
rem  C/f = 2.67 -> k=3, input_target=40. Also a hysteresis check: the
rem  controller must NOT jump to k=2 just because f > 40.
rem
rem  Expected: df C-target ... k=3, presenter tick 25.000 ms, output ~120 fps.
rem ===========================================================================
call "%~dp0df__run.bat" "05_45_c4" 45 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --run-sec 120"
