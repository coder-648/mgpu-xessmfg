#!/usr/bin/env bash
# ============================================================================
#  mgpu_xessmfg / scripts / build_windows.sh
#  从 WSL 构建 Windows 版本：把源码暂存到 C:\temp 下，再调 cmd.exe 执行
#  scripts\build_windows.bat（CMake + VS2022）。不改动源目录。
#  前置：Windows 侧已安装 CMake 与 VS2022 Build Tools；WSL 互通可用。
#  用法： bash scripts/build_windows.sh
# ============================================================================
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
STAGE="${MGPU2_STAGE:-/mnt/c/temp/mgpu_xessmfg}"

echo "[wsl] stage -> $STAGE"
rm -rf "$STAGE"
mkdir -p "$STAGE"

cp -r "$HERE/CMakeLists.txt" "$HERE/CMakePresets.json" \
      "$HERE/include" "$HERE/src" "$HERE/tests" "$HERE/tools" \
      "$HERE/third_party" "$HERE/scripts" "$STAGE/"

# cmd.exe 对 LF 的 .bat 不稳，转 CRLF
for f in "$STAGE"/scripts/*.bat; do sed -i 's/$/\r/' "$f"; done

echo "[wsl] invoking cmd.exe ..."
( cd "$STAGE" && cmd.exe /c scripts\\build_windows.bat )
