@echo off
rem ===========================================================================
rem  df_32 : DUMP 8 frames while the picture is STILL - is the game's MVJittered
rem           declaration true?
rem
rem  Why: we pass jitterOffset != 0 and do NOT set JITTERED_MV, which is only correct if
rem  the game's motion vectors really are un-jittered (that is what it declares). In a
rem  still scene the two cases look completely different in the dumped MV:
rem      MV ~ 0 everywhere                  -> declaration true (vectors are clean)
rem      MV alternates +-0.5 px every frame -> the vectors DO carry the Halton jitter and
rem                                             the declaration is wrong; the fix is to
rem                                             add --fg-jittered-mv
rem
rem  HOW TO RUN:
rem    1. in-game limiter = 50, stand completely still (no mouse movement, no NPC/moving
rem       object in view - a wall or the sky is ideal)
rem    2. double-click; 30 s, writes df_test\dump_static\f00..f07_{colour,depth,mv}.raw
rem    3. offline (repo root, needs numpy):
rem         python dynamic_frame\scripts\metrics_mv_quality.py "<df_test>\dump_static"
rem       and look at mean_mv in the report, or dump the raw MV mean directly.
rem   NOTE: metrics_mv_quality needs motion to tell signs apart - in a still scene it will
rem   report "no usable frame pairs" or a tiny mean_mv. That is expected: the answer here
rem   IS mean_mv, not the winner.
rem ===========================================================================
call "%~dp0df__run.bat" "32_dump_static" 50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --dump 8 --dump-after 200 --dump-dir dump_static --run-sec 30"
