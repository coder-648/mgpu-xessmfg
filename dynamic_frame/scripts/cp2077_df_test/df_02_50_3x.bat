@echo off
rem ===========================================================================
rem  df_02 : backpressure, FIXED 3x, game limited to 50 fps
rem
rem  The presenter tick is still 25 ms, so the consumer can only present 40
rem  inputs/s. The producer must block in Present until df_presented_seq has
rem  room (queue_target=2), i.e. the game's own input rate should be pulled
rem  from 50 toward ~40.
rem
rem  Expected in the log:
rem    df: Present credit wait active (target=2, pending=...)
rem    df_bp_timeout stays 0 (or very low) once the game settles
rem    the producer log publish interval drifts from ~20 ms toward ~25 ms
rem  A high df_bp_timeout means the consumer is not presenting that fast.
rem ===========================================================================
call "%~dp0df__run.bat" "02_50_3x" 50 "--mode 3x --interp 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --run-sec 120"
