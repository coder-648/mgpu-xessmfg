@echo off
rem ===========================================================================
rem  df_35 : the k=1 path (frame generation OFF, direct 1x) - MACHINERY TEST
rem
rem  Why: our controller never allowed k=1, so a scene the game can run at the panel
rem  rate (f_cap >= 120) would be throttled to 60 and 60 fake frames generated
rem  (ceil(120/130)=1 -> clamped to 2). AMD's own FI swapchain doc says the same thing:
rem    "If the application could run significantly faster than half the monitor refresh
rem     rate, FSR FG will slow down the application to half refresh rate ... disabling
rem     ... can result in less input latency."
rem
rem  The real 1x decision needs f_cap >= R, which 4K CP2077 never reaches (c_in ~9 ms
rem  => 1/c_in ~112 Hz, so L_r = 1.08 at 120 fps). This group therefore uses
rem  --df-force-1x to exercise the path mechanically:
rem    SetEnabled(0) + tick = 1 vblank + no interpolation.
rem
rem  HOW TO RUN: in-game limiter = 120 (or off). 60 s.
rem  Expect in the log:
rem    "df latency policy: ... 1x=allowed"
rem    "df 1x: frame generation OFF (SetEnabled -> SUCCESS (0)); C=120, f=120.00"
rem    "df state: ... k=1 (1x) f=120.00 L_r=1.0xx ..."
rem  Expect in the data: F_xn = 1.00, tick 8.333 ms (1x, 1.00 vblanks), presented ~120.
rem  THE PICTURE WILL JUDDER: 4K@120 is beyond the render card (L_r > 1), which is
rem  exactly the condition the real rule refuses. This group is about the machinery,
rem  not about a good experience.
rem ===========================================================================
call "%~dp0df__run.bat" "35_1x_test" 120 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 30000 --df-force-1x --run-sec 60"
