@echo off
rem ===========================================================================
rem  df_31 : DUMP 8 frames while the picture MOVES - offline MV/sign/scale check
rem
rem  Why: the audit's biggest open question is whether the MV we hand XeFG lines up
rem  with the colour (sign, scale, same frame), and whether the tagged grid matches the
rem  mv_scale we pass. Those are invisible at runtime - every counter stays normal while
rem  the picture ghosts. --dump writes colour/depth/MV raw + a meta file per frame, and
rem  metrics_mv_quality.py compares them offline under four hypotheses:
rem      meta_*  = the mv_scale we tagged (1920,1080)
rem      unit_*  = scale 1
rem      image_* = the colour/image size (3840,2160)
rem  plus both signs.
rem
rem  HOW TO RUN:
rem    1. in-game limiter = 50, stand somewhere with clear horizontal motion
rem       (walk forward / pan the camera slowly - NOT a menu, NOT a cutscene)
rem    2. double-click; it runs 30 s and writes df_test\dump_mv\f00..f07_{colour,depth,mv}.raw
rem    3. offline (repo root, needs numpy):
rem         python dynamic_frame\scripts\metrics_mv_quality.py "<df_test>\dump_mv"
rem
rem  Read the result:
rem    meta_plus   winning  -> the tagged MV matches the declared scale (sign and grid OK)
rem    image_plus  winning  -> the MV grid is one step above mv_scale: motion is
rem                            compressed by exactly that ratio (audit 1.2: 4K MV with a
rem                            1080p scale). Then df_27 (--up-target render) is the fix.
rem    meta_minus  winning  -> the sign is flipped for this title (would need --mv-flip)
rem    all four ~equal        -> MV and colour are not the same frame (pairing/transport)
rem ===========================================================================
call "%~dp0df__run.bat" "31_dump_mv" 50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --dump 8 --dump-after 200 --dump-dir dump_mv --run-sec 30"
