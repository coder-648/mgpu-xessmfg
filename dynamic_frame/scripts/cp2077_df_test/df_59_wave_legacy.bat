@echo off
rem ===========================================================================
rem  df_59 : E5 - the driving wave with the 0.1.9 estimator (A/B of df_43)
rem
rem  df_43 runs the same route with the new estimators. This is the old side
rem  (--df-rate-est median --df-no-pframe), so the pair answers one question:
rem  does a better estimator change how the controller rides a 48..56 wave?
rem
rem  Same walk as df_43: 0-60 s driving, 60-120 s fighting, 120-180 s driving.
rem  Limiter 50 for both.
rem
rem  Expect in the log:
rem    "df rate est: input=median-16, probe=endpoint ..., pframe=off"
rem  Compare with df_43 (df_wave.py gives both rows at once):
rem    probe max/min   both should be ~1.0-1.1 at a 50 limiter (the limiter
rem                    flattens the input; the wave lives in f_cap only when
rem                    the limiter is removed - that is df_42's job)
rem    switches/s      <= 0.2
rem    slip/s          the number to compare
rem
rem  Invalid: startup line missing "median-16"; or the route was different
rem  from df_43 (then the two are not comparable).
rem ===========================================================================
call "%~dp0df__run.bat" "59_wave_legacy" 50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-rate-est median --df-no-pframe --run-sec 180 --metrics-frames"
