#!/usr/bin/env bash
# ============================================================================
#  mgpu_xessmfg / scripts / deploy_cp2077.sh   （WSL 运行）
#
#  构建两个产物并安全部署到 CP2077 的 bin\x64。
#
#  安全默认（推荐首次真机）：
#    · fakerFG.dll 作为 nvngx_dlssg.dll 注入 -> 通过 DLSS-G 的 Evaluate 拿 MV/depth。
#    · **不替换 dxgi.dll**（我们的 dxgi 代理只转发 3 个导出，替换会崩游戏）。
#  显式 MGPU2_DEPLOY_DXGI=1 才替换 dxgi.dll（会先备份，且需先补全 dxgi 导出转发）。
#
#  用法：
#    GAME_DIR="/mnt/e/.../Cyberpunk 2077/bin/x64" ./scripts/deploy_cp2077.sh
#    MGPU2_DEPLOY_DXGI=1 ./scripts/deploy_cp2077.sh
# ============================================================================
set -euo pipefail

PROJ="$(cd "$(dirname "$0")/.." && pwd)"
GAME_DIR="${GAME_DIR:-/mnt/e/SteamLibrary/steamapps/common/Cyberpunk 2077/bin/x64}"
STAGE="/mnt/c/temp/mx_deploy"

echo "[deploy] project = $PROJ"
echo "[deploy] game    = $GAME_DIR"

# ---- 1) 构建产物 -----------------------------------------------------------
rm -rf "$STAGE"
mkdir -p "$STAGE"
cp -r "$PROJ/include" "$PROJ/src" "$PROJ/third_party" "$PROJ/scripts" "$STAGE/"
sed -i 's/$/\r/' "$STAGE/scripts/build_windows_products.bat"
( cd "$STAGE" && cmd.exe /c 'scripts\build_windows_products.bat' ) || {
    echo "[deploy] build FAILED"; exit 1; }
OUT="$STAGE/build-out"
[ -f "$OUT/mgpu_consumer.exe" ] && [ -f "$OUT/fakerFG.dll" ] || {
    echo "[deploy] products missing"; exit 1; }

# ---- 2) 校验游戏目录 -------------------------------------------------------
[ -d "$GAME_DIR" ] || { echo "[deploy] game dir not found: $GAME_DIR (set GAME_DIR=)"; exit 1; }

# ---- 3) consumer + XeSS 运行时 -> mgpu2\ ----------------------------------
mkdir -p "$GAME_DIR/mgpu2"
cp "$OUT/mgpu_consumer.exe" "$GAME_DIR/mgpu2/"
cp "$PROJ"/third_party/xess/bin/*.dll "$GAME_DIR/mgpu2/" 2>/dev/null || \
    echo "[deploy] WARN: xess runtime dlls not found under third_party/xess/bin"
cp "$OUT/fakerFG.dll" "$GAME_DIR/mgpu2/fakerFG.dll"

printf '@echo off\r\nset MGPU_PACE=1\r\nset MGPU_REFRESH_HZ=240\r\nset MGPU_K=2\r\necho starting mgpu_consumer (game should be running or start it now)\r\nmgpu_consumer.exe\r\n' \
    > "$GAME_DIR/mgpu2/run_consumer.bat"

# ---- 4) fakerFG.dll 作为 nvngx_dlssg.dll（备份原文件）---------------------
if [ -f "$GAME_DIR/nvngx_dlssg.dll" ] && [ ! -f "$GAME_DIR/nvngx_dlssg.dll.mgpu_bak" ]; then
    cp "$GAME_DIR/nvngx_dlssg.dll" "$GAME_DIR/nvngx_dlssg.dll.mgpu_bak"
    echo "[deploy] backed up nvngx_dlssg.dll -> .mgpu_bak"
fi
cp "$OUT/fakerFG.dll" "$GAME_DIR/nvngx_dlssg.dll"

# ---- 5) 可选：替换 dxgi.dll（危险，默认关）--------------------------------
if [ "${MGPU2_DEPLOY_DXGI:-0}" = "1" ]; then
    echo "[deploy] WARNING: replacing dxgi.dll with fakerFG.dll (backup made)."
    echo "[deploy]          Ensure dxgi export forwarding is complete, else game may fail to start."
    if [ -f "$GAME_DIR/dxgi.dll" ] && [ ! -f "$GAME_DIR/dxgi.dll.mgpu_bak" ]; then
        cp "$GAME_DIR/dxgi.dll" "$GAME_DIR/dxgi.dll.mgpu_bak"
    fi
    cp "$OUT/fakerFG.dll" "$GAME_DIR/dxgi.dll"
else
    echo "[deploy] dxgi.dll left untouched (safe). Set MGPU2_DEPLOY_DXGI=1 to proxy it."
fi

# ---- 6) 可选：替换 sl.interposer.dll（相机捕获；默认关）-------------------
if [ "${MGPU2_DEPLOY_SL:-0}" = "1" ]; then
    echo "[deploy] WARNING: replacing sl.interposer.dll with our proxy."
    echo "[deploy]          Our proxy loads sl.interposer_real.dll as backend."
    if [ -f "$GAME_DIR/sl.interposer.dll" ] && [ ! -f "$GAME_DIR/sl.interposer_real.dll" ]; then
        cp "$GAME_DIR/sl.interposer.dll" "$GAME_DIR/sl.interposer_real.dll"
        echo "[deploy] original sl.interposer.dll -> sl.interposer_real.dll"
    fi
    cp "$OUT/sl.interposer.dll" "$GAME_DIR/sl.interposer.dll"
else
    echo "[deploy] sl.interposer.dll left untouched (set MGPU2_DEPLOY_SL=1 for camera capture)."
fi

echo "[deploy] done."
echo "[deploy] run:  $GAME_DIR/mgpu2/run_consumer.bat  (with game running, DLSS-G on)"
echo "[deploy] logs: mgpu_consumer_metrics.jsonl in the mgpu2 working dir"
echo "[deploy] revert: copy nvngx_dlssg.dll.mgpu_bak back to nvngx_dlssg.dll"
