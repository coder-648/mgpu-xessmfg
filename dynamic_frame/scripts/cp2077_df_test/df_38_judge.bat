@echo off
rem ===========================================================================
rem  df_38 : v3 change adjudication - is the judge SILENT on legitimate changes?
rem
rem  v3 adds: every k change is a hypothesis. 1.5 s later we ask "can the game
rem  feed the new target?" If not: revert, log `k_revert`, back off 3 s -> 60 s.
rem  A judge that fires on healthy changes is worse than no judge, so that is
rem  what this run measures.
rem
rem  HOW TO RUN:
rem    1. in-game fps limiter = 60, wait for k=2
rem    2. press a key here to start
rem    3. at ~60 s change the limiter to 30  (needs k=4: ceil(120/30)=4)
rem    4. at ~130 s change it back to 60     (needs k=2 again)
rem    5. let it run to the end (200 s total); do not touch anything else
rem
rem  Probe period 8 s so each change is re-verified well inside the run.
rem
rem  PASS:
rem    `df solve: ... -> k=4` after the first change, `-> k=2` after the second
rem    NO `df judge: ... did not earn it` line  (a legitimate change must pass)
rem    `df mode:` shows S2 capped-us while the limiter is in charge
rem    optional: a `k_revert` is acceptable ONLY if the next k then holds >=10 s
rem  FAIL: `k_revert` on a healthy change, or k oscillates 2<->4 more than once.
rem ===========================================================================
call "%~dp0df__run.bat" "38_judge" 60 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-trace --run-sec 200 --metrics-frames"
