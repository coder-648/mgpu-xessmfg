@echo off
rem ===========================================================================
rem  df_14 : Q2 - the k switch transient, captured with --metrics-frames.
rem
rem  HOW TO RUN (order matters):
rem    1. set the in-game fps limiter to 40
rem    2. press a key here to start
rem    3. at ~60 s (halfway) change the limiter to 30 - change NOTHING else
rem    4. let it run to the end (120 s total)
rem
rem  The k=3 -> k=4 switch then lands in the middle of the trace, with a clean
rem  steady state on both sides. That is what the old 03 group could not give
rem  (there the switch happened at t=0, inside the first window).
rem
rem  Expect in the log: one "df C-target: ... -> k=4 (was 3)" around t=60 s.
rem  Expect in events.jsonl: exactly one k_switch.
rem  Expect in windows.jsonl: ONE window whose M4_budget_err / M9_short spike and
rem  whose hold histogram matches neither 3.00 nor 4.00 - the analyzer lists it
rem  under "switch windows" instead of mixing it into the steady state (Q5).
rem ===========================================================================
call "%~dp0df__run.bat" "14_step_40to30" 40 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --run-sec 120 --metrics-frames"
