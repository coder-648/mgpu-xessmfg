@echo off
rem ===========================================================================
rem  df_09 : 60 fps limiter + C4 + --df-probe   (standalone version of group 5
rem          in df_10_round2_all.bat - same args, same label).
rem
rem  Why the probe matters: with backpressure ON, the controller only ever sees
rem  the input rate the credit pins it to (C/k ~= 40). f_est can therefore never
rem  reach C/(k-1)*1.03, so k can never come down and the 60 group is stuck at
rem  3x. --df-probe releases the credit for 600 ms every ~8 s and measures the
rem  FREE rate from the producer's pub_seq, which is the only way to decide
rem  whether k=2 (16.7 ms tick) is actually reachable on this machine.
rem
rem  Expect in the log:
rem    df probe: window closed, free=5x.xx fps over ... us (... pubs)
rem    df C-target: ... -> k=2 (was 3) ...   (only if cost < 60% of the 2x tick)
rem  and in windows.jsonl: K_k_switches growing, P_total_ms vs the 16.7 ms tick.
rem ===========================================================================
call "%~dp0df__run.bat" "09_60_c4_probe" 60 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --df-probe --run-sec 120"
