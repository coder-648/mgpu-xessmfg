#!/usr/bin/env bash
# ============================================================================
#  mgpu_xessmfg / scripts / testharness / gen_trackb_harness.sh
#
#  生成 **Track B 真机测试目录**（单开目录；游戏目录只在用户点 02 时才动）：
#    E:\mgpu_trackb_test\
#      src\     源码副本（Windows 侧 cmake 构建）
#      bin\     产物（consumer/producer/fakerFG/cli + xess 运行时 + shaders\*.cso）
#      build\   Windows 构建目录
#      backup\game\  被替换的游戏文件备份（带 SHA256）
#      logs\    运行产物（MGPU_LOG_DIR 指到这里）
#      00_README.txt / 01_build.bat / 02_deploy.bat / 03_run_game.bat /
#      04_run_consumer.bat / 05_analyze.bat / 06_restore.bat / 07_collect.bat
#
#  用法：bash scripts/testharness/gen_trackb_harness.sh [/mnt/e/mgpu_trackb_test]
# ============================================================================
set -euo pipefail

PROJ="$(cd "$(dirname "$0")/../.." && pwd)"
DEST="${1:-/mnt/e/mgpu_trackb_test}"
TPL="$PROJ/scripts/testharness/templates"

echo "[harness] project = $PROJ"
echo "[harness] dest    = $DEST"
[ -d "$TPL" ] || { echo "[harness] templates missing: $TPL" >&2; exit 1; }

mkdir -p "$DEST"/{src,bin,logs,backup/game}

# 1) 源码同步（排除构建产物/本地日志；可重复执行）
echo "[harness] syncing source..."
rsync -a --delete \
  --exclude 'build*' --exclude 'dist' --exclude '.git' \
  --exclude '*.log' --exclude '*.jsonl' --exclude '*.tar.gz' \
  "$PROJ/" "$DEST/src/"

# 2) 模板 -> .bat / .txt（LF -> CRLF，Windows 友好）
for t in "$TPL"/*; do
  [ -f "$t" ] || continue
  base="$(basename "$t")"
  out="${base%.in}"
  awk '{ sub(/\r$/, ""); printf "%s\r\n", $0 }' "$t" > "$DEST/$out"
  chmod +x "$DEST/$out" 2>/dev/null || true
  echo "[harness] wrote $out"
done

echo
echo "[harness] done. 在 Windows 资源管理器打开："
echo "          E:\\mgpu_trackb_test\\00_README.txt"
echo "          然后按顺序点击：01_build -> 02_deploy -> 03_run_game -> 04_run_consumer"
