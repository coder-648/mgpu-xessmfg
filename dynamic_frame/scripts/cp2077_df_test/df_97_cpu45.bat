@echo off
rem ===========================================================================
rem  v0.1.135 - CPU / frame-limiter bound scene (out_min = 0.85), 120 s.
rem
rem  Why this run exists
rem  -------------------
rem  0.1.135 = 0.1.128's cost model, restored.  The cost of a gear is the per-frame
rem  GPU work  w = endw - begin  (credit-immune: throttling only idles the GPU
rem  between frames).  Every other candidate is shaped by our own throttle.
rem
rem    k_opt = min{ k' : w(k') <= k'*vblank/out_min }
rem
rem  w depends on k (one more interpolation = more work), so the per-gear table
rem  s_w_by_k[] is what makes x2 reachable: an UNMEASURED lower gear is tried once
rem  ("trial-down"), and BOTH the pass and the revert write that gear's measured w.
rem  (0.1.133 gated that trial with the CURRENT gear's w -- self-referential, so it
rem   never fired and Quality stayed at x3 forever.  That is what 0.1.135 fixes.)
rem
rem    in-game limiter = 45 fps  ->  w ~= 22.2 ms
rem    k_opt = min{ k' : 22.2 <= k'*8.333/0.85 } = 3      (k=2 needs <= 19.6 ms)
rem
rem  What to look for (0.1.137 log format - w is the ONLY criterion)
rem  ---------------------------------------------------------------
rem    "df k: hold k=3 (w=22.x b2=19.6 out=120.0 kopt=3 mode=3 8/8 ..)"
rem    only "cap" changes exist now; there is no trial-down / down-revert /
rem    underfill any more (they were the second criterion and caused the flapping).
rem    k must NOT bounce: K_k_switches <= 2-3 per 120 s
rem    windows.jsonl: K_df_c_ms = w (the cost), K_df_out_hz is panel-side only
rem
rem  MANUAL: play normally the whole 120 s with the limiter at 45.
rem  Afterwards run df_98_verify.bat.
rem ============================================================================
setlocal EnableExtensions
call "%~dp0df__run.bat" "97_cpu45" 45 "--df-pace=vrr --df-out-min=0.85 --interp 3 --interp-start 1 --unlock-mfg --mfg-model=keep2x --up-target render --df-queue 2 --df-kernel-depth 2 --df-presenter --df-vrr-floor=60 --report 20 --run-sec 120 --metrics-frames"
call :guard "97_cpu45"
endlocal
exit /b 0

:guard
set "LABEL=%~1"
set "NEWEST="
for /f "delims=" %%F in ('dir /b /o-d "%DF_LOG%\%LABEL%_*.log" 2^>nul') do (
    if not defined NEWEST set "NEWEST=%DF_LOG%\%%F"
)
if defined NEWEST (
    findstr /c:"dynamic_frame 0.1.193" "%NEWEST%" >nul 2>&1
    if errorlevel 1 (
        echo.
        echo [df] WARNING: %NEWEST%
        echo [df]   does not say "dynamic_frame 0.1.193" - this run is INVALID.
        echo.
    )
    findstr /c:"consumer DEVICE LOST" "%NEWEST%" >nul 2>&1
    if not errorlevel 1 (
        echo.
        echo [df] WARNING: the consumer LOST the device in this run.
        echo [df]   next: df_95_lowvram.bat ^(--no-upsample --df-k-max=3^)
        echo.
    )
)
echo.
echo [df] what to look for (0.1.135):
echo [df]   "df k: hold k=3 (c=22.x w=.. free=22.x ...)"  - limiter interval is in c
echo [df]   K_df_k_opt = 3, K_df_out_hz = 117..120, no 60 s up/down cycle
echo [df]   no "up aborted" / "down-revert" bursts
echo.
echo [df] next: run df_98_verify.bat
exit /b 0
