@echo off
rem ===========================================================================
rem  df_23 : host-memory leak bisection - GROUP D (XeFG loaded, zero interpolation)
rem
rem  Where we are:
rem      A df_20  k=4  30 batches/s  120 out frames/s   1.51 MB/s  (50.4 KB/batch)
rem      C df_22  k=2  60 batches/s  122 out frames/s   1.53 MB/s  (25.9 KB/batch)
rem    -> the leak tracks OUTPUT FRAMES, 12.7 KB each, independent of batch rate.
rem    PDH and our per-batch Present path are already excluded.
rem
rem  The two remaining candidates both count per output frame, and in the normal
rem  design "XeFG generated frames = k x flips", so no run mode could split them.
rem  This group breaks that identity: --df-no-interp keeps libxess_fg loaded (the
rem  proxy swap chain needs it) but asks for 0 interpolated frames, and the
rem  presenter ticks 1 vblank:
rem        flips      = 120/s      generated frames = 0
rem  Compare the leak rate of the "our RSS" row with df_20:
rem        ~0 MB/s        -> leak is per GENERATED FRAME  (inside libxess_fg)
rem        ~1.5 MB/s      -> leak is per FLIP            (AMD UMD, present path)
rem
rem  How to run: in-game limiter = 30, play normally, double-click, wait 120 s.
rem  Expect in the log:
rem      [lock] --df-no-interp: SetNumInterpolatedFrames(0) -> success (0)
rem      [lock] C2.1 presenter: fixed tick 8.333 ms (1x, 1.00 vblanks)
rem  If SetNumInterpolatedFrames(0) is rejected, this group cannot answer the
rem  question - note the error line and stop using it.
rem ===========================================================================
call "%~dp0df__run.bat" "23_leak_nointerp" 30 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --run-sec 120 --df-no-interp"
