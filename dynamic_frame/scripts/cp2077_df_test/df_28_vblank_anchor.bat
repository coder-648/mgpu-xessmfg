@echo off
rem ===========================================================================
rem  df_28 : PHASE LOCK - anchor the presenter tick to DWM composition
rem
rem  Control-plane audit 2026-11-28 (DESIGN_CHAIN_AUDIT part 2): our presenter tick is
rem  a free-running wall clock (k * refresh_ms()), while the frames themselves are
rem  flipped by XeFG's internal pacer thread on the display's own clock. Two clocks,
rem  no phase lock -> the residual 2.1% of batches that land on 2 or 4 vblanks instead
rem  of 3 (hold3 = 97.9% in df_25).
rem
rem  This group is df_25 with ONE extra flag: --df-vblank, which anchors the tick to
rem  DwmFlush (the compositor's vblank) instead of the wall clock.
rem
rem  Judge by data (compare with df_25 at the same place):
rem    M5_hold3 share      97.9% -> higher is better (100% is the ceiling)
rem    M8_alt per window   ~1 -> lower
rem    phase / M9_short    should shrink
rem    P_present_ms        may rise slightly (we now wait for the compositor) - that
rem                        is expected and is the cost side of this trade
rem  Also note whether "df sync: pub_age" changes: it is bounded by our poll rate.
rem ===========================================================================
call "%~dp0df__run.bat" "28_vblank_anchor" 50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 30000 --df-vblank --run-sec 120"
