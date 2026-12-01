@echo off
rem ===========================================================================
rem  df_26 : CONTENT-FIRST (beat-first) - the A/B partner of df_25
rem
rem  This is the same scene, same limiter, same 120 s as df_25. The ONLY change is
rem  --df-beat-max 25: instead of raising k until k*f reaches 120 (and throttling
rem  the game down to 120/k), the controller is allowed to keep k=2, leave the
rem  input alone, and accept that some vblanks show a repeated frame.
rem
rem  What the two runs are, in numbers (measured 2026-11-28, f=50 scene):
rem    df_25 smooth-first : k=3, content 40 fps, hold 3vb 97.9%, alt 32/1k,
rem                         credit holds the game at 40 fps
rem    df_26 beat-first   : k=2, content 50 fps, hold 2vb ~55% / 3vb ~41%,
rem                         alt 749/1k, ~20 vblanks/s show a repeated frame
rem  So: df_25 trades 20% of the content for a perfect cadence, df_26 keeps the
rem  content and shows a 20 Hz beat. WHICH ONE LOOKS BETTER IS A JUDGEMENT ONLY
rem  THE EYES CAN MAKE - that is the whole point of this pair.
rem
rem  Why 25 and not 60: the number is "repeats per second I am willing to see".
rem    f=50 -> k=2 -> 100 Hz -> 20 repeats/s   (accepted)
rem    f=45 -> k=2 -> 90 Hz  -> 30 repeats/s   (rejected -> falls back to k=3, throttled)
rem  So 25 accepts anything from ~47.5 fps up. Lower it (e.g. 12) to only accept
rem  the cheap cases (f>=54); raise it to 30 to include f=45.
rem
rem  CHECK FIRST (same invalid criterion as df_25):
rem    the log must say  applied maxInterpolatedFrames (capacity) = 3 -> up to 4x
rem    and               df k policy: beat-first (accept up to --df-beat-max ...)
rem    and               df beat: free=50.xx fps, k=2 keeps 100.xx content fps and
rem                      costs 20.xx repeats/s (<= 25) - not throttling
rem  If the last line never appears, the probe said f <= 47.5 and the controller
rem  correctly refused (that scene cannot afford k=2).
rem
rem  How to run: in-game limiter = 50, stand in the SAME spot as df_25, then:
rem    1. df_25_probe_calib.bat   (smooth-first, 120 s)
rem    2. df_26_beat_first.bat    (beat-first,   120 s)
rem    3. look at both. Then df_99_collect.bat.
rem ===========================================================================
call "%~dp0df__run.bat" "26_beat_first" 50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 30000 --df-beat-max 25 --run-sec 120"
