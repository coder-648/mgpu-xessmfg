@echo off
rem ============================================================================
rem  run_fg_switch_realdata_var.bat - REAL DATA (2077 v18_raw) FG<->1X switching
rem  with VARIABLE segment lengths (consumer close/restart cadence varies):
rem    on/off = 6000/1800, 11000/3500, 5000/1500, 9000/2800, 7000/4000,
rem             5000/1600, 8000/6000, 6000/20000  (ms; ends in long off)
rem  override: FG_SWITCH_DATA / FG_SWITCH_FRAMES / FG_SWITCH_HOST_SECS /
rem            FG_SWITCH_SCRIPT / FG_SWITCH_SHOTS
rem ============================================================================
if not defined FG_SWITCH_DATA set "FG_SWITCH_DATA=D:\mgpu_dataset\20261219_r10_v18_raw"
if not defined FG_SWITCH_SCRIPT set "FG_SWITCH_SCRIPT=on:6000,off:1800,on:11000,off:3500,on:5000,off:1500,on:9000,off:2800,on:7000,off:4000,on:5000,off:1600,on:8000,off:6000,on:6000,off:20000"
if not defined FG_SWITCH_FRAMES set "FG_SWITCH_FRAMES=2480"
if not defined FG_SWITCH_HOST_SECS set "FG_SWITCH_HOST_SECS=100"
call "%~dp0run_fg_switch_realdata.bat"
exit /b %errorlevel%
