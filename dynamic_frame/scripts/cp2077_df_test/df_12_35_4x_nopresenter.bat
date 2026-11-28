@echo off
rem ===========================================================================
rem  df_12 : 35 fps + FIXED 4x, **no --df-presenter** -> the only configuration
rem          where the batch cadence sees a NON-INTEGER spacing (Q1).
rem
rem  Why not --df-presenter: the presenter's C-target pins the input to C/k
rem  (= 30 fps at k=4), so the spacing becomes exactly 4.000 vb and the
rem  non-integer case never appears (that is df_04's job). Without the presenter
rem  the batch cadence follows the game: 1000/35 = 28.571 ms = 3.4286 vb
rem  -> predicted hold3 57.1% / hold4 42.9%.
rem
rem  Trade-off to expect (not a bug): 35 x 4 = 140 Hz > 120 Hz panel, so ~14.3%
rem  of the generated outputs cannot be displayed. That drop happens inside the
rem  swapchain, so windows.jsonl shows M4_budget_err ~ 0 while M1_mean_vb = 3.43.
rem  The 14.3% is exactly the "q_pred=14.3%" figure in DYNAMIC_CADENCE section 12.2.
rem
rem  Expect: "mode: fixed 4x" + interp=3 in the log; M6_q_meas ~ 0;
rem          M5_hold3 ~57%, M5_hold4 ~43%; no k switch (fixed mode).
rem
rem  RISK: this is the ONLY script in the set that runs without --df-presenter
rem  (every other group needs it for the C-target/credit). With it off the
rem  consumer falls back to the arrival-driven path, which has not been exercised
rem  by any df_* run yet. If the log shows no "out:" lines, or every window has
rem  M1_batches = 0, that fallback is not usable in this build: record it as a
rem  negative result and SKIP this group (do not retry - it costs 90 s each time).
rem ===========================================================================
call "%~dp0df__run.bat" "12_35_4x_nobp" 35 "--mode 4x --interp 3 --unlock-mfg --mfg-model=keep2x --run-sec 90"
