@echo off
rem ===========================================================================
rem  df_07 : free run, FIXED 3x, no --run-sec. For eyeballing smoothness and
rem          for trying the in-game limiter at other values.
rem
rem  Stop with Ctrl+Alt+End (the consumer exits and the log is kept).
rem ===========================================================================
call "%~dp0df__run.bat" "07_free_3x" "?" "--mode 3x --interp 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed"
