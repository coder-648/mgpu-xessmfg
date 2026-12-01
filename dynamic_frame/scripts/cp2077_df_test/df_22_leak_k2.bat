@echo off
rem ===========================================================================
rem  df_22 : host-memory leak bisection - GROUP C (k=2, twice the batches)
rem
rem  Groups A/B (df_20/df_21) proved the leak is NOT the PDH sampling:
rem      A (250 ms):  RSS +173 MB / 114 s = 1.51 MB/s = 50.4 KB per batch
rem      B (5000 ms): RSS +174 MB / 116 s = 1.51 MB/s = 50.1 KB per batch
rem  Both at k=4 = 30 batches/s = 120 output frames/s.  So the leak is
rem      50.4 KB x 30 = 1.51 MB/s (per batch)
rem      12.6 KB x 120 = 1.51 MB/s (per output frame)
rem  and those two cannot be told apart at k=4. This group runs k=2.
rem
rem  Read the "== leak check ==" table and compare with df_20:
rem      ~3.0 MB/s (doubles)  -> leak is PER BATCH  (our per-Present path:
rem                              command list / allocator / a staging buffer)
rem      ~1.5 MB/s (same)     -> leak is PER OUTPUT FRAME (XeFG/libxess_fg
rem                              internal, 12.6 KB per generated frame)
rem
rem  How to run: in-game limiter = 60, play normally, double-click, wait 120 s.
rem  Same duration as df_20 or the rates are not comparable.
rem ===========================================================================
call "%~dp0df__run.bat" "22_leak_k2" 60 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --run-sec 120 --df-quality-cap 2"
