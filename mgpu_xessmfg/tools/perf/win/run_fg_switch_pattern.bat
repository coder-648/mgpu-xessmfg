@echo off
rem ============================================================================
rem  run_fg_switch_pattern.bat - FG<->1X continuous switching with synthetic
rem  BLACK/WHITE STRIPE pattern (frame-id tiles + GT MV/depth), for visual check.
rem  Uses formal consumer env (stream fr_direct + async + streamExec) via the
rem  same pipeline as run_fg_switch_realdata.bat.
rem  overrides: FG_SWITCH_FRAMES / FG_SWITCH_HOST_SECS / FG_SWITCH_SCRIPT / FG_SWITCH_SHOTS
rem ============================================================================
set "FG_SWITCH_PATTERN=1"
if not defined FG_SWITCH_SCRIPT set "FG_SWITCH_SCRIPT=on:10000,off:3000,on:10000,off:3000"
if not defined FG_SWITCH_FRAMES set "FG_SWITCH_FRAMES=2700"
if not defined FG_SWITCH_HOST_SECS set "FG_SWITCH_HOST_SECS=100"
call "%~dp0run_fg_switch_realdata.bat"
exit /b %errorlevel%
