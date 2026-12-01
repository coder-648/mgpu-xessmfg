@echo off
rem ===========================================================================
rem  df_11 : optional - same as group 1 (40 / 3x) but with the UI patch path on.
rem
rem  Why: the default recipe is --streams=mv,depth only, so P2_ui_patch / P2_ui_unblend
rem  are 0 by construction and the UI composition cost is never measured.
rem  --ui-unblend adds the ui + hudless requests. The deployed fakerFG.ini is
rem  UiPatch=1 / HudlessStream=1 / UiStream=0, so this measures the stream-4 PATCH
rem  path (P2_ui_patch); P2_ui_unblend stays 0 because stream 3 is off in the ini.
rem
rem  Expect in windows.jsonl: P2_ui_patch_ms ~ 0.5-2 ms, P_total_ms up by that much.
rem ===========================================================================
call "%~dp0df__run.bat" "11_40_3x_ui" 40 "--mode 3x --interp 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --ui-unblend --run-sec 90"
