@echo off
rem ===========================================================================
rem  df_51 : E2 - does anchoring the tick to DWM buy slip, and what does it cost
rem
rem  Why re-test on v3.10: df_28 measured --df-vblank on v3.2 and the tick was
rem  then still self-accumulating (late_ms +0.3 ms). A19a moved the anchor to the
rem  wake instant and late_ms went to 0.000, phase to 0.519 (middle of the
rem  interval). Whether DwmFlush still helps now that the phase is already
rem  centred is an open question - and it is the only candidate left for the
rem  remaining 1.19 slip/s (HANDOFF 9.8, open item 4).
rem
rem  This is df_36 with ONE extra flag: --df-vblank. DWM composition is the thing
rem  the panel actually syncs to; our QPC tick is not (they drift a few ppm).
rem
rem  Expect in the log:
rem    "C2.1 presenter: fixed tick 25.000 ms (3x, 3.00 vblanks); post-pair ready queue
rem     Q=1; ... , vblank-anchored, free-rate probe (calibration)"
rem    "df state: ... k=3 ..."   (k must not change just because the anchor moved)
rem  Expect in the data (vs df_36: slip 1.19/s, phase 0.519, P_present 2.9 ms):
rem    slip/s        lower is the win - the number to beat is 1.19
rem    phase_p99     <= 0.25 vb
rem    P_present_ms  may rise (we now wait for composition)
rem    T3_p50        may rise by up to one vblank (8.3 ms) - that is the COST,
rem                  measure it, do not assume it
rem    K_pending     unchanged (this flag must not touch the depth)
rem
rem  Decision rule: ship --df-vblank only if slip drops by more than the extra
rem  latency is worth. A slip win with +8 ms p50 is a product choice, not a bug;
rem  write both numbers down in the round-10 table.
rem
rem  Invalid: no anchored-tick log line, or the run's refresh changed (check
rem  run.json refresh_hz = 120).
rem ===========================================================================
call "%~dp0df__run.bat" "51_vblank" 50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-vblank --run-sec 120 --metrics-frames"
