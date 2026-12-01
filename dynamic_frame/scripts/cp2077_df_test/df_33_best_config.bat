@echo off
rem ===========================================================================
rem  df_33 : the configuration the 5th round actually preferred (BEST CONFIG)
rem
rem  Round-5 status (2026-11-28 07:24 collect) - read this before trusting the flags:
rem    T1 baseline (4K MV/depth, queue 2)  smooth, HUGE latency   ~174 ms estimated
rem    T3 --up-target render               **VOID**: the flag was parsed inside the
rem                                        --upsample block, and neither script passes
rem                                        --upsample, so T3 ran with T1's exact
rem                                        configuration (both logs say 3840x2160).
rem                                        Its "better picture" cannot be attributed.
rem                                        FIXED in the build this script ships with.
rem    T5 --df-queue 1                     VALID (log: Q=1, queue_target=1):
rem                                        alt 54 -> 39/1k, felt smoother AND lower
rem                                        latency                      -> adopted here
rem    T4 --df-vblank                      no measurable change          -> not adopted
rem    T2 --df-beat-max 25                k fell to 2 at 23.4 repeats/s and felt
rem                                        "a bit stuttery" -> 25 is too permissive
rem  So this group = T1 + the two candidates, and it is the FIRST run where
rem  --up-target render actually takes effect.
rem
rem  PRE-CHECK (the group is invalid without these three lines):
rem    "--up-target render: joint MV/depth reconstruction targets the game render size"
rem    "reconstruction targets 1920x1080"
rem    "xefg-in: mv=1920x1080 depth=1920x1080"
rem  plus  "post-pair ready queue Q=1"
rem
rem  What the data said for the two winners:
rem    T3 (void, but the k=3 numbers are still T1's): hold3 96.2%  alt 51/1k  P_present 2.92
rem    T5 queue 1:                                    hold3 95.4%  alt 39/1k  P_present 5.93
rem    (T5 also drifted to k=4 for 3 windows: hold4 91.7%, alt 8/1k - very stable)
rem
rem  This is the group to keep in the rotation: it is the baseline for whatever we
rem  change next (the df_control_tick replacement).
rem ===========================================================================
call "%~dp0df__run.bat" "33_best_config" 50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 30000 --run-sec 120 --metrics-frames"
