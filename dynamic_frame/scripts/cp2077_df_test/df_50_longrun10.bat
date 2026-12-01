@echo off
rem ===========================================================================
rem  df_50 : E1 - TEN MINUTES at the candidate shipping defaults
rem
rem  Why: every accepted number is 120-180 s. Three things only show up over
rem  ten minutes: slot/handle growth (T2_slot_age_max, RSS), memory leaks
rem  (the 2026-11-28 bisection found 13.2 KB/flip in a third-party flip chain), and
rem  slow drift of the probe/f_cap (a game whose rate creeps down as the scene
rem  streams in). This group is the soak test for the configuration we intend to
rem  ship (same flags as df_46: queue 1, depth 2, probe 8 s).
rem
rem  No --metrics-frames: 600 s of per-batch trace is hundreds of MB and the
rem  questions above are answered by windows.jsonl + RSS.
rem
rem  This is df_46 with ONE change: --run-sec 120 -> 600.
rem
rem  Expect in the log / windows.jsonl (compare the FIRST and LAST 60 s):
rem    K_k_switches     0-2 for the whole run
rem    K_pending        <= 2 throughout (no creep)
rem    T2_slot_age_max  flat between the first and the last minute (any upward
rem                     slope means slots are not being recycled)
rem    bp_timeout       0
rem    M5_hold3         >= 98% in both the first and the last minute
rem    I_dup_ratio      < 0.5 (a frozen colour capture is the usual "10 min" trap)
rem  And outside the metrics: Task Manager -> dynamic_frame.exe private bytes
rem  should be FLAT. +1 MB/s is the leak signature measured on 2026-11-28.
rem
rem  Invalid: the run ends early (Ctrl+Alt+End) before 540 s, or the game's own
rem  autosave/menu was opened (I_dup_ratio spikes or the limiter changes).
rem ===========================================================================
call "%~dp0df__run.bat" "50_longrun10" 50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --run-sec 600"
