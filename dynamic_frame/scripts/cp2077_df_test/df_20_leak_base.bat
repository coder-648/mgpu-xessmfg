@echo off
rem ===========================================================================
rem  df_20 : host-memory leak bisection - GROUP A (baseline)
rem
rem  Why (measured 2026-11-28 04:50, 400 s run):
rem      our RSS   +478 MB / 340 s = 1.41 MB/s = 51.2 KB per batch (k=4, 30/s)
rem      both GPUs' VRAM, non-local and the handle count stayed FLAT
rem      and P_throttle stepped 0.2 ms -> 17 ms when RSS crossed ~500 MB
rem      while every other quantity (input interval, k, F_xn, 3D util) was flat
rem
rem  This group is the baseline. Compare with df_21 (PDH sampling / 20):
rem      df_21 RSS growth ~= 1/20 of this group -> PDH array formatting is the leak
rem      df_21 about the same                  -> not PDH; next try
rem                                                set DF_EXTRA=--no-depth
rem                                                set DF_EXTRA=--no-ui-unblend
rem      in between                            -> two sources; fix PDH first
rem
rem  How to run:
rem    1. in-game fps limiter = 30, play normally (do not sit in a menu)
rem    2. double-click this file; it exits by itself after 120 s
rem    3. then df_21_leak_pdh5s.bat, also 120 s
rem    4. hand back both metrics\<stamp> folders (or the last line of windows.jsonl)
rem
rem  Both groups must use the same duration and the same limiter, otherwise the
rem  leaked amounts are not comparable.
rem ===========================================================================
call "%~dp0df__run.bat" "20_leak_base" 30 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --run-sec 120"
