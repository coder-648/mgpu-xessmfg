@echo off
rem ============================================================================
rem  run_fg_switch_pattern_var.bat - same black/white stripe FG<->1X switching
rem  but with VARIABLE segment lengths (consumer close/restart cadence varies):
rem    on/off = 6000/1800, 11000/3500, 5000/1500, 9000/2800, 7000/4000,
rem             5000/1600, 8000/6000, 6000/20000  (ms; ends in long off)
rem  override: FG_SWITCH_FRAMES / FG_SWITCH_HOST_SECS / FG_SWITCH_SCRIPT / FG_SWITCH_SHOTS
rem ============================================================================
set "FG_SWITCH_PATTERN=1"
if not defined FG_SWITCH_SCRIPT set "FG_SWITCH_SCRIPT=on:6000,off:1800,on:11000,off:3500,on:5000,off:1500,on:9000,off:2800,on:7000,off:4000,on:5000,off:1600,on:8000,off:6000,on:6000,off:20000"
if not defined FG_SWITCH_FRAMES set "FG_SWITCH_FRAMES=2520"
if not defined FG_SWITCH_HOST_SECS set "FG_SWITCH_HOST_SECS=95"
call "%~dp0run_fg_switch_pattern.bat"
exit /b %errorlevel%
