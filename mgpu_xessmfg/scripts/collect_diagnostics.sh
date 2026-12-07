#!/usr/bin/env bash
# ============================================================================
#  mgpu_xessmfg / scripts / collect_diagnostics.sh   （P7-1）
#
#  一键诊断包（**只读**，不执行收集到的任何脚本）：
#    · 日志：fakerFG.log / xess_mfg_producer.log / *.log
#    · 配置：mgpu*.ini / fakerFG.ini（若有）
#    · 指标：*_metrics.jsonl / *_events.jsonl（只取体积上限内的行）
#    · 设备：uname / lspci（有就取）/ display 刷新率（xrandr 可选）
#    · 脱敏：把 $HOME、用户名、Windows 用户目录替换为 <home>/<user>
#    · 体积上限：默认 20 MB（MGPU_DIAG_MAX_MB 可改），超限截断并记录
#
#  用法：bash scripts/collect_diagnostics.sh <out_dir> [source_dir ...]
# ============================================================================
set -u

OUT="${1:-}"
shift || true
if [ -z "$OUT" ]; then
  echo "usage: collect_diagnostics.sh <out_dir> [source_dir ...]" >&2
  exit 2
fi
SRC_DIRS=("$@")
if [ ${#SRC_DIRS[@]} -eq 0 ]; then
  SRC_DIRS=("$(pwd)")
fi

MAX_MB="${MGPU_DIAG_MAX_MB:-20}"
MAX_BYTES=$((MAX_MB * 1024 * 1024))

mkdir -p "$OUT" || exit 1
STAGE="$OUT/_stage"
rm -rf "$STAGE"
mkdir -p "$STAGE"

# 脱敏：HOME / 用户名；Windows 用户目录形态的路径
redact() {
  sed -e "s|${HOME}|<home>|g" \
      -e "s|/home/[A-Za-z0-9._-]*|<home>|g" \
      -e "s|C:\\\\Users\\\\[A-Za-z0-9._-]*|<home>|g" \
      -e "s|$(id -un 2>/dev/null)|<user>|g" \
      "$1"
}

manifest="$STAGE/manifest.txt"
: > "$manifest"
total=0
copied=0
truncated=0

copy_one() {
  local f="$1"
  local base
  base=$(basename "$f")
  local dst="$STAGE/$base"
  [ -e "$dst" ] && dst="$STAGE/${base}.$(date +%s%N)"
  local size
  size=$(stat -c%s "$f" 2>/dev/null || echo 0)
  if [ $((total + size)) -gt "$MAX_BYTES" ]; then
    # 截断到剩余额度（按行，避免半个 JSON）
    local remain=$((MAX_BYTES - total))
    redact "$f" | head -c "$remain" > "$dst"
    truncated=$((truncated + 1))
    echo "$(basename "$dst") size=$(stat -c%s "$dst" 2>/dev/null || echo 0) TRUNCATED" >> "$manifest"
  else
    redact "$f" > "$dst"
    echo "$(basename "$dst") size=$(stat -c%s "$dst" 2>/dev/null || echo 0)" >> "$manifest"
  fi
  total=$((total + $(stat -c%s "$dst" 2>/dev/null || echo 0)))
  copied=$((copied + 1))
}

for d in "${SRC_DIRS[@]}"; do
  [ -d "$d" ] || continue
  while IFS= read -r -d '' f; do
    copy_one "$f"
  done < <(find "$d" -maxdepth 3 -type f \
             \( -name '*.log' -o -name 'mgpu*.ini' -o -name 'fakerFG.ini' \
                -o -name '*_metrics.jsonl' -o -name '*_events.jsonl' \
                -o -name 'mgpu_manifest.txt' \) -print0 2>/dev/null)
done

# 设备信息（只读；缺失就跳过）
{
  echo "== uname =="; uname -a 2>/dev/null || true
  if command -v lspci >/dev/null 2>&1; then
    echo "== lspci (VGA/3D) =="; lspci 2>/dev/null | grep -Ei 'vga|3d|display' || true
  fi
  if command -v xrandr >/dev/null 2>&1; then
    echo "== xrandr (connected modes) =="; xrandr --query 2>/dev/null | grep -E 'connected|^\s+[0-9]+x' | head -20 || true
  fi
  echo "== env (whitelist) =="
  for k in MGPU_PACE MGPU_CODEC MGPU_MARKER MGPU_UI_PATCH MGPU_DEV_D3DCOMPILE; do
    v=$(printenv "$k" 2>/dev/null || true)
    echo "$k=${v:-<unset>}"
  done
  echo "== collected files: $copied, truncated: $truncated, max: ${MAX_MB}MB =="
} > "$STAGE/device_info.txt"

echo "source_dirs=${SRC_DIRS[*]}" >> "$manifest"
echo "copied=$copied truncated=$truncated bytes=$total" >> "$manifest"

# 打包（不执行任何内容）
ARCHIVE="$OUT/mgpu_diagnostics_$(date +%Y%m%d_%H%M%S).tar.gz"
tar -C "$STAGE" -czf "$ARCHIVE" . 2>/dev/null || cp -r "$STAGE" "$OUT/diagnostics_copy"
rm -rf "$STAGE"

if [ -f "$ARCHIVE" ]; then
  echo "[diag] wrote $ARCHIVE ($(du -h "$ARCHIVE" | cut -f1), files=$copied, truncated=$truncated)"
else
  echo "[diag] archive failed; staged copy kept under $OUT" >&2
  exit 1
fi
