@echo off
rem ===========================================================================
rem  df_18 : NO external fps limiter - the v1 target operating mode.
rem
rem  Every other group sets the in-game / RTSS limiter, which means the input
rem  rate we measure is one WE chose, not one the render card can sustain. This
rem  group is the opposite: leave the limiter OFF (or at the panel rate) and let
rem  the producer's Present credit decide. That is the whole claim of v1 -
rem  "the user does not need a frame limiter; the algorithm balances the cards".
rem
rem  HOW TO RUN: turn the in-game fps limiter OFF (unlimited) before starting.
rem  The "? fps" in the banner means "no limiter expected".
rem
rem  Expect:
rem    * f_est pinned to C/k (60 at k=2, 40 at k=3): the credit is doing the work
rem    * "df probe: ... free=NN.NN fps" shows the REAL headroom of the render card
rem    * k settles within ~10 s and then holds (dwell >= 3 s, K_k_switches small)
rem    * hold distribution single-bucket, gap = 0/1k
rem
rem  Read this group as: "can we replace the external limiter with our credit?"
rem  If f_est is pinned but probe_free is far above C/k, the credit is holding
rem  back render headroom - that is the (m,k,C) optimisation target for later.
rem ===========================================================================
call "%~dp0df__run.bat" "18_no_limiter" "?" "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --df-presenter --df-pace=fixed --df-probe --run-sec 180"
