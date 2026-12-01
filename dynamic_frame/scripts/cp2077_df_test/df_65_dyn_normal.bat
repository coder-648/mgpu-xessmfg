@echo off
rem ===========================================================================
rem  df_65 : R13-A - a REAL dynamic scene, normal policy (the trace + baseline)
rem
rem  Why this pair exists: the model must be validated on dynamic scenes, not on
rem  synthetic ones. But a switch's cost cannot be read off a single dynamic run:
rem  every k change there happens together with a rate change (that is why
rem  replay_gate refused G2a on V6).
rem
rem  So R13 collects the SAME dynamic scene twice:
rem      df_65  normal policy                     -> rate trace + baseline alt/hold
rem      df_66  identical + forced k cycling      -> the switch cost, in situ
rem  and the analysis subtracts them (difference-in-differences):
rem      cost(t) = alt_66(t) - alt_65(t)   near the forced switches of df_66
rem  Everything else in the two runs is the same scene, so it cancels.
rem
rem  THE WALK (identical in df_65 and df_66; this is the dynamic profile):
rem    0-60 s    drive in the city          (medium, ~55-60 derived)
rem    60-120 s  fight / crowd              (heavy, dips toward 45-50)
rem    120-180 s drive back                 (recovers)
rem  Same save, same route, limiter 50 for BOTH runs. Do not touch quality.
rem
rem  Probe period 2 s (the minimum): this is the observation band we want the
rem  model's --trace to use. Both runs pay the same probe cost, so it cancels.
rem
rem  Expect in the log:
rem    "df probe: calibration every 2000 ms"
rem    "df rate est: input=timestamp-span(16), probe=endpoint ..., pframe=off"
rem  Invalid: the route/timing differs from df_66, or the limiter moved.
rem ===========================================================================
call "%~dp0df__run.bat" "65_dyn_normal" 50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 2000 --df-trace --run-sec 180 --metrics-frames"
