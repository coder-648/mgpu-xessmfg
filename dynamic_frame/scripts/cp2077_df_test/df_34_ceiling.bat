@echo off
rem ===========================================================================
rem  df_34 : the honest ceiling - a scene where 120 Hz is impossible
rem
rem  Step 2 of the clean-slate plan (2026-11-28): the controller now solves
rem      k = ceil(R / f_cap),  f_cap = min(f_cpu, 1000/c_in_p95)
rem  and when even k_max cannot reach the panel rate it must SAY SO instead of
rem  under-supplying (the old code just kept presenting and let the picture judder).
rem
rem  HOW TO RUN: in-game fps limiter = 25, then double-click. 120 s.
rem
rem  Expect in the log (new line, only appears in this situation):
rem    df cap: 120 Hz is unreachable here - f_cap=25.xx fps (probe) x k=4 = 100.0 Hz;
rem            keeping k=4 and reporting the ceiling
rem  Expect in the data:
rem    k = 4 steady, F_xn = 4.00, I_game ~= 40 ms (the game's own 25 fps is the limit,
rem    the credit does not push it further)
rem    hold is a 4/5-vblank mix (25x4 = 100 Hz on a 120 Hz panel = 20 vblanks/s with no
rem    new frame) - that is the honest picture of "cannot be smooth here", not a bug
rem  If instead you see k climbing past 4 or the credit pressing the game harder than
rem  25 fps, the f_cap path is wrong.
rem ===========================================================================
call "%~dp0df__run.bat" "34_ceiling" 25 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 15000 --run-sec 120"
