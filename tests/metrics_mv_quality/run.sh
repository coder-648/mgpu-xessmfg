#!/usr/bin/env bash
# metrics_mv_quality.py 的端到端自检：用合成 dump 验证它能把
#   (a) 正确约定  (b) mv_scale 用错  (c) 符号反了
# 四种情况分开（第 4 个：颜色比 MV 网格大一档 -> image_* 必须赢）。数值通道需要 numpy；没有 numpy 时只跑 --check 并明确跳过。
#   tests/metrics_mv_quality/run.sh
set -euo pipefail
cd "$(dirname "$0")/../.."

# 找一个带 numpy 的解释器（本机 conda base 里有，系统 python3 里没有）。
PY=""
for cand in "${PYTHON:-}" python3 "$HOME/miniconda3/bin/python" python; do
    [ -n "$cand" ] || continue
    if "$cand" -c "import numpy" 2>/dev/null; then PY="$cand"; break; fi
done
[ -z "$PY" ] && PY="python3"

tmp="${TMPDIR:-/tmp}/mgpu_mv_quality"
rm -rf "$tmp"; mkdir -p "$tmp"

SCRIPT=dynamic_frame/scripts/metrics_mv_quality.py
GEN=tests/metrics_mv_quality/gen.py
fail=0

check() {   # case  expected_winner
    local case="$1" want="$2"
    python3 "$GEN" "$tmp/$case" "$case"
    local out
    out="$("$PY" "$SCRIPT" "$tmp/$case" --stride 1)"
    local got
    got="$(printf '%s\n' "$out" | sed -n 's/^1 *\([a-z_]*\) .*/\1/p' | head -1)"
    local err
    err="$(printf '%s\n' "$out" | sed -n 's/^1 *[a-z_]* *\([0-9.]*\) .*/\1/p' | head -1)"
    printf '%-14s winner=%-12s err=%s (want %s)\n' "$case" "$got" "$err" "$want"
    if [ "$got" != "$want" ]; then fail=1; fi
    if ! awk "BEGIN{exit !($err < 0.001)}"; then fail=1; fi
}

if ! "$PY" -c "import numpy" 2>/dev/null; then
    echo "numpy not found - running the parse-only check instead (needs numpy for the numeric pass)"
    python3 "$GEN" "$tmp/mv_ok" mv_ok
    "$PY" "$SCRIPT" "$tmp/mv_ok" --check
    echo "SKIP numeric (no numpy)"
    exit 0
fi

echo "python: $PY"
check mv_ok        meta_plus
check mv_scale_bad unit_plus
check mv_sign_flip meta_minus
check mv_grid_half image_plus

if [ "$fail" -ne 0 ]; then echo "FAILED"; exit 1; fi
echo "4 case(s), 0 failure(s)"
