@echo off
rem ===========================================================================
rem  df_52 : E3 - a 120 fps input must NOT switch frame generation off
rem
rem  Why: k=1 (FG off) is gated by a hysteresis that only opens when the game can
rem  do MORE than the panel: enter at f_cap >= 1.05*R, stay at f_cap >= 0.95*R
rem  (D10). At a 120 limiter the input is exactly the panel rate, so 120 < 126 and
rem  the owner must stay at k=2 (feed 60, interpolate to 120). This group is the
rem  negative test of that gate: it must not toggle, and every toggle resets
rem  XeFG's history (visible as a hitch).
rem
rem  This is df_36 with two changes: the limiter 50 -> 120, and --df-allow-1x
rem  (without the flag the gate cannot fire at all, so the test would be vacuous).
rem
rem  Expect in the log:
rem    "df latency policy: ... 1x=allowed ..."
rem    "df state: f_cap=120.xx fps (probe) k=2 closed=1 f=60.00 ..."
rem    NO "df 1x: frame generation OFF" line anywhere.
rem  Expect in the data:
rem    K_fg_off     0 for the whole run
rem    k            2, F_xn 2.00
rem    M5_hold2     >= 95% (60 fps content, 2 vblanks per batch)
rem    I_game_ms    ~16.7 ms (the credit throttles 120 -> 60; that is intended)
rem
rem  If "df 1x: ... OFF" DOES appear here, the 1.05*R entry line is wrong (or the
rem  probe is measuring >126 because the limiter is not actually holding 120) -
rem  check the in-game limiter first, then the gate arithmetic.
rem
rem  Invalid: the game is not limited (I_game_ms ~5 ms and f_cap >126), or
rem  --df-allow-1x missing from run.json's args.
rem ===========================================================================
call "%~dp0df__run.bat" "52_input120" 120 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-allow-1x --run-sec 120 --metrics-frames"
