@echo off
rem ===========================================================================
rem  df_40 : v3.4 - a step that really needs one MORE frame (60 -> 35)
rem
rem  Boundary arithmetic (R = 120 Hz):
rem    35 fps -> R/f = 3.43  -> closed form k=4, and 3x would give
rem    3*35 = 105 Hz = 87.5% of the panel -> far below the 97% dead-zone edge,
rem    so the band MUST take the step. 40 fps (df_39) is the opposite case:
rem    R/f = 3.000 exactly, 3*40 = 120 = 100%, the band must HOLD at 3.
rem  Run both: df_39 proves the dead zone holds, df_40 proves it does not block.
rem
rem  HOW TO RUN:
rem    1. in-game fps limiter = 60, wait for k=2
rem    2. press a key here to start
rem    3. at ~60 s change the limiter to 35 and change NOTHING else
rem    4. let it run to the end (150 s total)
rem
rem  PASS:
rem    after the change: "df solve: ... -> k=4" within one probe period (15 s)
rem    and it does NOT fall back afterwards (K_k_switches stays 1 for the run)
rem    no "df judge: ... did not earn it" / no k_revert
rem    df state: shows k=4 with f_cap ~35 (source probe)
rem ===========================================================================
call "%~dp0df__run.bat" "40_step_60to35" 60 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 15000 --run-sec 150"
