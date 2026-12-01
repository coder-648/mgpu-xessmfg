@echo off
rem ===========================================================================
rem  df_57 : E2 - the SAME 55 fps, with the complete 0.1.9 estimator
rem
rem  df_56 is the new path. This group turns both estimators back off:
rem    --df-rate-est median   (input: 16-point median of 1 ms intervals)
rem    --df-no-pframe         (no per-frame free-rate reconstruction)
rem  so it is exactly what 0.1.9 would have done at 55 fps.
rem
rem  Expect in the log:
rem    "df rate est: input=median-16, probe=endpoint ..., pframe=off"
rem  Expect in windows.jsonl:
rem    K_f_cap_src       1 or 2 (probe / median), never 4
rem    K_f_free_frame_hz 0
rem    K_probe_free_hz   54.29 / 57.14 style steps (2.86 Hz = 1000/350 ms)
rem    K_k_switches      the noisier one; compare with df_56 on the same spot
rem
rem  This pair (df_56 vs df_57) is the acceptance for the estimator work:
rem  same limiter, same spot, same length, only the estimator differs.
rem ===========================================================================
call "%~dp0df__run.bat" "57_est55_legacy" 55 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-rate-est median --df-no-pframe --run-sec 180 --metrics-frames"
