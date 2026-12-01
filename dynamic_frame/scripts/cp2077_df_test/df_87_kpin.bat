@echo off
rem ===========================================================================
rem  df_87 : R56 - non-VRR, INPUT-FIRST k (--df-k-pin), no beat
rem
rem  Why: df_86 (0.1.59) proved that changing the interpolated count while frames
rem  are in flight costs ~17.7 ms (0.1.59 log: warm-up 0-8 us with an idle
rem  swapchain, 17676 us for the first real switch) -> per-batch variable frame
rem  count is impossible with this XeFG build. So the non-VRR answer is not beat:
rem  it is to keep k at the value that does NOT throttle the game.
rem
rem  --df-k-pin makes k = round(C/f_cap) and disables the AIMD/legacy k loops, so
rem  the game keeps running at its own 35-40 fps (render card stays loaded) and
rem  k never drifts to 4 (= credit 30 = the 30x4 collapse).
rem
rem  PROCEDURE: same route and same settings as df_81 / df_86, 120 s.
rem
rem  Criteria (compare with df_81 @0.1.57 and df_86 @0.1.59):
rem    K_k_credit            = 3 for the whole run (no 30x4)
rem    I_game_ms             25-28.6 ms (35-40 fps) - the game is NOT throttled
rem    K_game_gpu_pct        80-90 % (render card loaded)
rem    K_rep_exact_pct       <= 3 %   (the price: 105-120 output, occasional hold)
rem    K_hold_frames         small; each hold is k frames (unavoidable here)
rem    K_interp_switch_us_max = 0    (no count switching at all)
rem ===========================================================================
setlocal EnableExtensions
call "%~dp0df__run.bat" "87_kpin" 60 "--mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 1 --df-kernel-depth 2 --df-presenter --df-pace=fixed --df-probe --df-probe-period-ms 8000 --df-k-pin --df-trace --run-sec 120 --metrics-frames"
call :guard "87_kpin"
endlocal
exit /b 0

:guard
set "LABEL=%~1"
set "NEWEST="
for /f "delims=" %%F in ('dir /b /o-d "%DF_LOG%\%LABEL%_*.log" 2^>nul') do (
    if not defined NEWEST set "NEWEST=%DF_LOG%\%%F"
)
if defined NEWEST (
    findstr /c:"dynamic_frame 0.1.75" "%NEWEST%" >nul 2>&1
    if errorlevel 1 (
        echo.
        echo [df] WARNING: %NEWEST%
        echo [df]   does not say "dynamic_frame 0.1.75" - this group is INVALID.
        echo.
    )
)
exit /b 0
