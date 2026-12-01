@echo off
rem ===========================================================================
rem  df_08 : same steady-state condition as df_01, but only 30 s and with
rem          --metrics-frames, so frames.jsonl (one line per presented batch) exists.
rem
rem  Purpose: a short trace that can be re-analysed offline (any metric).
rem  Expect : windows.jsonl   M6_q_meas ~ 0, M8_alt = 0, M4_budget_err = 0
rem           frames.jsonl    out_vb steady at 3.0, phase drifts slowly
rem ===========================================================================
call "%~dp0df__run.bat" "08_40_3x_trace" 40 "--mode 3x --interp 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --run-sec 30 --metrics-frames"
