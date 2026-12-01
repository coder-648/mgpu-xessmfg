@echo off
rem ===========================================================================
rem  df_27 : MV/depth tagged at the GAME RENDER size instead of the output size
rem
rem  Chain audit 2026-11-28, suspicion #6 (the big one):
rem    our --upsample rebuilds MV+depth to 3840x2160 (the capture/output size), and we
rem    hand XeFG motionVectorScale = (1920, 1080) - the MV SOURCE grid, i.e. the game's
rem    render size. The SDK says:
rem      - "Motion vectors specify the screen-space motion in pixels"
rem      - "Low-res motion vectors are a texture at the resolution of the input to the
rem         super-sampling pass; high-res at the target resolution"
rem      - HIGH_RES_MV init flag is "Deprecated. Setting this flag has no effect."
rem    So the library has to infer the MV grid from the tagged resourceSize:
rem      resourceSize 3840x2160 + scale 1920  ->  uv * 1920 / 3840  =  HALF the motion
rem      resourceSize 1920x1080 + scale 1920  ->  uv * 1920 / 1920  =  correct (low-res)
rem    The first reading is what we run today. If it is the true one, every interpolated
rem    frame lands halfway between the two real frames, which shows up as double edges /
rem    ghosting on fast motion and is invisible when the camera is still.
rem
rem  This group is df_25 with ONE extra flag: --up-target render (MV+depth tagged at the
rem  game's render size 1920x1080, i.e. the SDK's "low-res" class). Everything else - the
rem  limiter, k, the probe schedule - is identical, so the only difference is the pair.
rem
rem  How to judge (data):
rem    the log must show   --upsample: ... to the game render size ...
rem                        reconstruction targets 1920x1080
rem                        xefg-in: mv=1920x1080 depth=1920x1080
rem    If any of those says 3840x2160 the flag did not take effect and the run is void.
rem
rem  How to judge (eyes): stand somewhere with FAST horizontal camera motion (driving or
rem  panning), and compare with df_25 at the same spot:
rem    - single sharp edges on moving objects  -> the motion is right
rem    - doubled / smeared edges that "trail"  -> the motion is halved (this group vs df_25
rem      will tell which one does it)
rem  Both groups must be recorded in the same session, same place, same limiter.
rem ===========================================================================
call "%~dp0df__run.bat" "27_up_render" 50 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 30000 --run-sec 120"
