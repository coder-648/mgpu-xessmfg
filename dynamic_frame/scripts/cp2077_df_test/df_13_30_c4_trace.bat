@echo off
rem ===========================================================================
rem  df_13 : 30 fps / C4 + --metrics-frames, 30 s.
rem
rem  Purpose (Q3/Q9): decide whether the +-1 vb spill (7.3% @3vb / 7.5% @5vb,
rem  symmetric, zero drift) is a PHASE SLIP or input jitter. One 3vb batch means
rem  the batch arrived 8.3 ms (25%) early - that is not small jitter.
rem
rem  Read after the run:
rem    frames.jsonl -> around every out_vb=3 sample, does `phase` jump by ~1
rem                    vblank and come back within ~2 batches?
rem                           yes -> presenter re-anchor  (fix: keep the anchor)
rem                           no  -> the input really was early (jitter)
rem
rem  Expect: M5_hold4 ~85%, hold3 ~7%, hold5p ~7%, q_meas = 0,
rem          alt ~6-11 per window (this is normal for 30/4x, not a fault).
rem ===========================================================================
call "%~dp0df__run.bat" "13_30_c4_trace" 30 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --run-sec 30 --metrics-frames"
