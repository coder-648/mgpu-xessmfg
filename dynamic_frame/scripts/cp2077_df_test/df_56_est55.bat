@echo off
rem ===========================================================================
rem  df_56 : E1 - the estimator at a KNOWN 55 fps (the new 0.1.11 path)
rem
rem  Why 55: it is the worst case for the old estimators. 350 ms at 55 fps is
rem  19.25 publications, so counting gave 19 or 20 -> 54.29 / 57.14 Hz (a 5%
rem  false spread), and frame_qpc_ms (1 ms) made 18.18 ms read as 18 or 19.
rem  Both are coarser than the 2<->3 dead zone (58.2..58.8 = 0.60 Hz).
rem
rem  0.1.11 replaces them:
rem    probe  f = dpub / (t_last - t_first)      [QPC us]      ~0.3%
rem    input  f = (n-1) / span over 16 frames    [ms]          ~0.34%
rem    pframe f = 1/(dt_pub - wait) per frame    [depth gate]  ~1%
rem
rem  Set the limiter to 55 and stay still. Nothing else changes vs df_36.
rem
rem  Expect in the log:
rem    "df rate est: input=timestamp-span(16), probe=endpoint ..., pframe=on"
rem  Expect in windows.jsonl:
rem    K_f_cap_src       4 for almost every window (pframe)
rem    K_f_free_frame_hz 55 +- 1
rem    K_probe_free_hz   55 +- 0.5, and consecutive samples differ by <1 Hz
rem    K_k_switches      0-2   (k=3: 3*55=165 >= 116.4, 2*55=110 < 117.6 -> hold)
rem    M5_hold3          >= 98%
rem
rem  Invalid: the startup line lacks "timestamp-span(16)" or "pframe=on", or the
rem  in-game limiter is not actually 55 (I_game_ms ~18 ms is the check).
rem ===========================================================================
call "%~dp0df__run.bat" "56_est55" 55 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --run-sec 180 --metrics-frames"
