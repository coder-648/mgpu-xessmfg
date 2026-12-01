@echo off
rem ===========================================================================
rem  df_49 : B1 - the beat-first policy at the one limiter where it can bite
rem
rem  Why 55, not 50: --df-beat-max N only fires when the "no throttle" choice
rem  costs at most N repeated vblanks per second:
rem
rem    k_lo    = floor(R / f)          = floor(120 / 55) = 2
rem    repeats = R - k_lo * f          = 120 - 110      = 10
rem
rem  At a 50 limiter repeats is 20, so beat-max 10 can never be accepted - the
rem  group would be a silent no-op (that is why the earlier "23 repeats", "10 was
rem  never tried" notes exist). At 55 the cost is exactly 10, so this is the
rem  boundary case: the policy must accept it, k must fall from 3 to 2, and the
rem  input must NOT be throttled to 40 any more.
rem
rem  This is df_36 (queue 1, depth 2, probe 8 s) with two changes:
rem    limiter 50 -> 55, and --df-beat-max 10
rem
rem  Expect in the log:
rem    "df k policy: beat-first (accept up to --df-beat-max repeats/s instead of throttling)"
rem    "df beat: free=55.xx fps, k=2 keeps 110.0 content fps and costs 10.0 repeats/s (<= 10) - not throttling"
rem  Expect in the data (vs df_36, which throttles to 40 fps content at k=3):
rem    k            2 for the whole run (one switch at most)
rem    M5_hold2     dominant (~55%), M5_hold3 the rest (~41%) - NOT a single bucket
rem    M8_alt       jumps to hundreds/1k   <- this is the price, by design
rem    F_xn         ~2.00
rem    I_game_ms    ~18 ms (the game keeps its own 55 fps; we stop pushing it to 40)
rem
rem  This group is judged by EYE as much as by data: "smooth but 40 fps content"
rem  vs "55 fps content with skipped vblanks". Stand in the same spot as df_36 and
rem  drive the same route for the two to be comparable.
rem
rem  Invalid: "df k policy: smooth-first" (flag did not parse), or k stays 3 with
rem  a "df beat: ... > 10" line (then the arithmetic above does not hold because
rem  the probe read something other than ~55).
rem ===========================================================================
call "%~dp0df__run.bat" "49_beat10" 55 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-beat-max 10 --run-sec 150 --metrics-frames"
