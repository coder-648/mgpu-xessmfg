@echo off
rem ===========================================================================
rem  df_61 : OPTIONAL - per-frame free rate ON, to re-test the reconstruction
rem
rem  History: v0.1.11 shipped pframe ON. The first real round
rem  (collect_20261129_052645) showed it overestimates by ~2x:
rem      src=4 windows 84-100% had f_frame > 1.2 x probe
rem      f_frame p50 95-104 Hz vs probe 50-54 Hz
rem      every such window forced k=2 -> switches 6-22 vs 0 for the legacy side
rem  So it is OFF by default now (040_cadence.inc) and only this flag turns it
rem  back on. The formula assumes the credit/depth wait and the game's render
rem  time add up; on this pipeline they do not (the game can already be
rem  rendering the next frame while Present waits).
rem
rem  Use this group only when the formula changes (e.g. subtracting only the
rem  part of the wait that actually delayed the NEXT publication, or using the
rem  producer's own frame timing instead of the publish interval).
rem
rem  Expect in the log:
rem    "df rate est: ... pframe=on (depth-gated)"
rem    possibly "df rate: frame-wise .. vs probe .. - distrusting it for this session"
rem  What to measure (vs df_36 at the same spot):
rem    K_f_free_frame_hz / K_probe_free_hz  ratio - must stay inside 0.8..1.25
rem    K_f_cap_src                          how many windows take src=4
rem    K_k_switches                         must not exceed df_36
rem
rem  Any window with K_f_cap_src=4 and f_frame > 1.25*probe is a FAIL, even if
rem  the switch count happens to look fine.
rem ===========================================================================
call "%~dp0df__run.bat" "61_pframe_on" 50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-pframe --run-sec 120 --metrics-frames"
