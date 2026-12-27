@echo off
rem ============================================================================
rem  run_fg_switch_pbz_var.bat - PBZ real-data (slraw) FG<->1X switching with
rem  VARIABLE on/off segment lengths (same schedule as the 2077 variable run).
rem    data: E:\mgpu_dataset\pbz_slraw_20261221_052643
rem ============================================================================
if not defined FG_SWITCH_DATA set "FG_SWITCH_DATA=E:\mgpu_dataset\pbz_slraw_20261221_052643"
if not defined FG_SWITCH_SCRIPT set "FG_SWITCH_SCRIPT=on:6000,off:1800,on:11000,off:3500,on:5000,off:1500,on:9000,off:2800,on:7000,off:4000,on:5000,off:1600,on:8000,off:6000,on:6000,off:20000"
if not defined FG_SWITCH_FRAMES set "FG_SWITCH_FRAMES=2480"
if not defined FG_SWITCH_HOST_SECS set "FG_SWITCH_HOST_SECS=100"
call "%~dp0run_fg_switch_realdata.bat"
exit /b %errorlevel%
