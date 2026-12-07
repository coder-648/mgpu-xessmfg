#!/usr/bin/env bash
# ============================================================================
#  mgpu_xessmfg / scripts / deploy_trackb.sh   （WSL；暂不实机时先备好）
#
#  Track B 布局：验证版注入内核(fakerFG) + 我们的 v1 producer + 我们的 consumer。
#   · 内核 fakerFG.dll 作 dxgi/nvngx/fakerFG 三别名（注入/架构伪装/采集 MgpuFgFrame）；
#   · 我们的 xess_mfg_producer.dll（协议 v1）→ 共享纹理/fence；
#   · 我们的 mgpu_consumer.exe（XmConsumer 读 v1 + 自研 present/tag + 遥测）。
#  全部可逆备份。
# ============================================================================
set -euo pipefail
PROJ="$(cd "$(dirname "$0")/.." && pwd)"
GAME_DIR="${GAME_DIR:-/mnt/e/SteamLibrary/steamapps/common/Cyberpunk 2077/bin/x64}"
STAGE="/mnt/c/temp/mx_deployb"
KERNEL="${KERNEL:-$(cd "$PROJ/.." && pwd)/dynamic_frame/build/fakerFG.dll}"

echo "[deployB] project=$PROJ game=$GAME_DIR"
echo "[deployB] kernel=$KERNEL"
[ -f "$KERNEL" ] || { echo "[deployB] kernel fakerFG.dll not found (set KERNEL=)"; exit 1; }
[ -d "$GAME_DIR" ] || { echo "[deployB] game dir not found (set GAME_DIR=)"; exit 1; }

# 1) 构建产物
rm -rf "$STAGE"; mkdir -p "$STAGE"
cp -r "$PROJ/include" "$PROJ/src" "$PROJ/third_party" "$PROJ/scripts" "$PROJ/producer" "$STAGE/"
sed -i 's/$/\r/' "$STAGE/scripts/build_windows_products.bat"
( cd "$STAGE" && cmd.exe /c 'scripts\build_windows_products.bat' ) || { echo "[deployB] build FAILED"; exit 1; }
OUT="$STAGE/build-out"
for f in mgpu_consumer.exe xess_mfg_producer.dll; do
  [ -f "$OUT/$f" ] || { echo "[deployB] missing $f"; exit 1; }
done

# 2) 备份并放置内核（dxgi/nvngx/fakerFG）
cd "$GAME_DIR"
[ -f nvngx_dlssg.dll ] && [ ! -f nvngx_dlssg.dll.mgpuB_bak ] && cp nvngx_dlssg.dll nvngx_dlssg.dll.mgpuB_bak || true
[ -f dxgi.dll ] && [ ! -f dxgi.dll.mgpuB_bak ] && cp dxgi.dll dxgi.dll.mgpuB_bak || true
cp -f "$KERNEL" dxgi.dll
cp -f "$KERNEL" nvngx_dlssg.dll
cp -f "$KERNEL" fakerFG.dll

# 3) 我们的 producer + consumer
cp -f "$OUT/xess_mfg_producer.dll" xess_mfg_producer.dll
mkdir -p mgpu2
cp -f "$OUT/mgpu_consumer.exe" mgpu2/
cp -f "$PROJ/third_party/xess/bin/libxess_fg.dll" mgpu2/ 2>/dev/null || true
cp -f "$PROJ/third_party/xess/bin/libxell.dll" mgpu2/ 2>/dev/null || true
cp -f "$PROJ/third_party/xess/bin/libxess.dll" mgpu2/ 2>/dev/null || true

# 4) fakerFG.ini（1:1 纹理、码流关）——如缺失则用 dynamic_frame 模板
if [ ! -f fakerFG.ini ] && [ -f "$PROJ/../dynamic_frame/fakerFG.ini" ]; then
  cp "$PROJ/../dynamic_frame/fakerFG.ini" fakerFG.ini
fi

# 5) 启动脚本
printf '@echo off\r\ncd /d "%%~dp0"\r\ncd mgpu2\r\necho Track B consumer (XmConsumer v1)\r\nmgpu_consumer.exe\r\npause\r\n' > run_trackb.bat

echo "[deployB] done. Run $GAME_DIR/run_trackb.bat with the game running (DLSS FG ON)."
echo "[deployB] revert: copy *.mgpuB_bak back (nvngx_dlssg.dll / dxgi.dll)."
