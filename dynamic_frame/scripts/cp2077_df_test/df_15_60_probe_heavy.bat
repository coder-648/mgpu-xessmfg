@echo off
rem ===========================================================================
rem  df_15 : Q6 - 60 fps + C4 + --df-probe, 180 s, **in a heavy scene**.
rem
rem  Where to stand: a crowded street (Japantown / Afterlife queue), rain, or
rem  fast driving so the game's own fps drops to ~50-55 with the limiter at 60.
rem  The question is whether k oscillates 2<->3 when the free rate sits between
rem  the two targets. If the free rate stays above 58 the answer is trivial.
rem
rem  Expect: K_k_switches <= 3 over 180 s, and dwell >= 3 s between switches.
rem          If you see more, that is the Q6 finding - note the scene and time.
rem ===========================================================================
call "%~dp0df__run.bat" "15_60_probe_heavy" 60 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --df-probe --run-sec 180"
