@echo off
rem ===========================================================================
rem  VRR 基线（0.1.66 默认值）—— 35-40 fps 输入 x3 -> 117 张不同画面
rem
rem  2026-11-30 真机 88 实测：K_hold_frames=0 / K_frozen_ms=0 / K_distinct=117 /
rem  I_game=25.45ms(39.3fps) / 渲染卡 88%。这是当前定稿形态。
rem
rem  前提（缺一不可）：
rem   1. 显示器 OSD: FreeSync / Adaptive-Sync = ON
rem   2. AMD Adrenalin -> 显示 -> AMD FreeSync = ON
rem   3. Windows 设置 -> 显示 -> 显卡 -> 可变刷新率 = ON
rem   4. 显示器输入接 AMD（补帧卡）那一路，NVIDIA 那一路在 Windows 里禁用
rem   5. 亲眼确认 OSD 刷新率在 48-120 之间跟着画面变
rem
rem  不支持 VRR 的机器：在下面的参数里加 --df-pace=fixed（它会自动把 k 交回
rem  AIMD；如果仍要输入优先，再加 --df-k-pin）。
rem
rem  用法：游戏先进到主菜单/存档，再运行本脚本。Ctrl+Alt+End 提前结束。
rem ===========================================================================
setlocal
cd /d "%~dp0"

if not exist "%~dp0dynamic_frame.exe" (
  echo [vrr] dynamic_frame.exe not found in %cd%
  pause
  exit /b 1
)

tasklist /fi "imagename eq Cyberpunk2077.exe" | find /i "Cyberpunk2077.exe" >nul
if errorlevel 1 (
  echo [vrr] Cyberpunk2077.exe is not running - start the game first, then run this.
  pause
  exit /b 1
)

set "LOG=%~dp0dynamic_frame_vrr.log"
echo [vrr] log: %LOG%
rem  默认即基线：--df-pace=vrr + --df-k-pin + auto VRR 窗口（0.1.66），
rem  所以这里不再重复写那三个开关；见 docs/BASELINE_R63_2026-11-30.md。
"%~dp0dynamic_frame.exe" --game Cyberpunk2077.exe ^
  --mode 4x --interp 3 --interp-start 2 --unlock-mfg --mfg-model=keep2x ^
  --up-target render --df-queue 1 --df-kernel-depth 2 ^
  --df-presenter --df-probe --df-probe-period-ms 8000 ^
  --streams=mv,depth --overlay-layered --wgc-minint 0 ^
  --pool 4 --latency 1 --fg-rt-mode auto --report 40 ^
  > "%LOG%" 2>&1

echo exit=%errorlevel%
echo log: %LOG%
pause
