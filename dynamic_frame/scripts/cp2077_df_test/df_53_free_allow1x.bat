@echo off
rem ===========================================================================
rem  df_53 : E4 - the OTHER side of the 1x gate: a game faster than the panel
rem
rem  dt_52 proves 120 fps (= the panel) must stay at k=2. This group is the case
rem  the gate exists for: no limiter, a scene the render card can drive faster
rem  than 120, so f_cap >= 126 and interpolating is pure waste (130 -> 60 -> 120
rem  with 60 fake frames). With --df-allow-1x the owner should go to k=1: FG off,
rem  one real frame per vblank, no interpolation at all.
rem
rem  WHERE TO STAND: an interior / corridor / low-load spot that reaches >126 fps
rem  at 1080p-ish settings. If the scene cannot exceed 126 the group still has a
rem  result, but it is "no false 1x", not "1x works" - write down which one you got.
rem
rem  This is df_52 with ONE change: the limiter is removed ("? fps" in the banner).
rem
rem  Expect in the log:
rem    "df latency policy: ... 1x=allowed ..."
rem    "df 1x: frame generation OFF (SetEnabled -> SUCCESS (0)); C=120, f=1xx.xx"
rem    "df state: ... k=1 (1x) f=120.00 ..."
rem  Expect in the data:
rem    K_fg_off     1 for the whole stretch (and F_xn = 1.00)
rem    tick         8.333 ms (1.00 vblank)
rem    I_game_ms    ~7 ms (nothing is throttled; the game runs its own rate)
rem    M5_hold1     100% (one real frame per vblank)
rem
rem  THE ACCEPTANCE NUMBER is the toggle count: "df 1x:" lines should be 1-2 for
rem  the whole run. A scene hovering at 120-126 fps will chatter (enter at 126,
rem  stay at 114) - count the toggles before judging the picture.
rem
rem  Invalid: f_cap never reaches 126 (then this group did not test the gate -
rem  move to a lighter spot), or the log shows no "df 1x:" line at all.
rem ===========================================================================
call "%~dp0df__run.bat" "53_free_allow1x" "?" "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-allow-1x --run-sec 120 --metrics-frames"
