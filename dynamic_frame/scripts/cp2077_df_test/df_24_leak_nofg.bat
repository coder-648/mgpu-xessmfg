@echo off
rem ===========================================================================
rem  df_24 : host-memory leak - is the interpolation pass the allocator?
rem
rem  Why (measured 2026-11-28):
rem      df_20  30 fps, k=4   30 batches/s   120 images/s   +1.545 MB/s  13.2 KB/image
rem      df_22  60 fps, k=2   60 batches/s   120 images/s   +1.549 MB/s  13.2 KB/image
rem      -> the leak is per image DELIVERED TO THE SWAPCHAIN: not per batch and
rem         not per interpolated frame (those two change by 2x / 0.67x between
rem         df_20 and df_22; the leak did not).
rem
rem  Result of THIS group (2026-11-28 05:31): 59.9 batches/s, 59.9 images/s,
rem      RSS +0.774 MB/s = 13.2 KB/image. Exactly half of df_20, because only
rem      half of the images are presented => the leak does not need the
rem      interpolation pass.
rem
rem  What this group does NOT decide (verified in the log of that run):
rem      --no-fg only skips SetEnabled(1). libxess_fg.dll is still loaded,
rem      xellD3D12CreateContext still succeeds, InitFromSwapChainDesc and
rem      GetSwapChainPtr still succeed, so every Present still goes through
rem      xefgSwapChainPresent. "No-fg" therefore rules out a
rem      per-interpolated-frame allocation; it does NOT put Intel out of the
rem      present path, and the 2x2 table in DESIGN_RENDER_SIDE 7.18 could not
rem      have decided the vendor this way (see the correction in 7.19).
rem
rem  The vendor question is answered by tests\swapchain_leak (7.19): a plain
rem  D3D12 flip chain with no XeFG and no XeLL, same 4K / 120 flips/s:
rem      AMD RX 6750 GRE  32.0.21045.29003   +1.565 MB/s   13.4 KB/flip
rem      NVIDIA 3080 Ti   32.0.16.1742        -0.024 MB/s   -0.2 KB/flip
rem  => the per-flip allocation is the AMD UMD's. That 60 s program, not this
rem  group, is what verifies a driver change (and it needs no game running).
rem
rem  How to run:
rem    1. in-game fps limiter = 60, play normally (do not sit in a menu)
rem    2. double-click this file; it exits by itself after 120 s
rem    3. hand back metrics\<stamp> (or the last line of windows.jsonl)
rem ===========================================================================
call "%~dp0df__run.bat" "24_leak_nofg" 60 "--mode 4x --interp 3 --df-presenter --df-pace=fixed --no-fg --run-sec 120"
