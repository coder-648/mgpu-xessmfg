@echo off
rem ===========================================================================
rem  df_16 : 10 min at 30 fps / C4, no per-frame trace (the file would be 30 MB).
rem
rem  Purpose: the only check that CANNOT be done from a 30 s run - does anything
rem  grow with time? Specifically T2_slot_age_max (ring oldest->newest distance),
rem  P4_slot_drop_per1k, and the ready-queue histogram P3_q0..q7.
rem
rem  Expect: T2_slot_age_max flat (no upward trend), slot_drop = 0/1k,
rem          P3_q* concentrated in the same bucket at 1 min and at 10 min.
rem  If slot_age grows linearly -> a slot is never released (leak).
rem
rem  Use the restroom first; Ctrl+Alt+End stops it early and keeps the data.
rem ===========================================================================
call "%~dp0df__run.bat" "16_long_10min" 30 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --run-sec 600"
