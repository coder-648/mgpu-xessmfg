#!/usr/bin/env bash
# ============================================================================
#  mgpu_xessmfg / tools / perf / run_matrix.sh
#
#  按 55_PERF_MATRIX_PLAN.md §3 的 7 组矩阵，在**复现台（Windows + git-bash）**上
#  逐项跑：设置环境变量 → 起 fr_harness + mgpu_vrr_host → 跑 $DURATION 秒 →
#  优雅关消费者（先 WM_CLOSE，等不到再 /F）→ 日志就地留在 runs/<tag>/。
#
#  为什么要有这个脚本：55 §3 原来引用的 /tmp/run_variant.sh 只在复现机 /tmp 里，
#  仓库里没有 ⇒ 换台机器就不可复现。这个版本把矩阵定义（matrix.tsv）和流程都
#  落进仓库；bench/ 下的 bat 仍由复现台提供（不复制，避免和出货脚本打架）。
#
#  用法（在 mgpu_xessmfg 根目录，git-bash）：
#     bash tools/perf/run_matrix.sh --dry-run          # 只打印将执行的命令
#     bash tools/perf/run_matrix.sh                    # 跑全部 7 项
#     bash tools/perf/run_matrix.sh --only 03_fr_100   # 单项复跑
#     bash tools/perf/run_matrix.sh --duration 40 --warmup 3
#
#  可覆盖的环境变量：
#     MGPU_CONSUMER_CMD   默认 bench/98_harness_consumer.bat
#     MGPU_HARNESS_CMD    默认 bench/_fr_harness_run.bat
#     MGPU_LOG_ROOT       默认 <repo>/logs/matrix
#  约定：两个 bat 内部不要再硬设 MGPU_LOG_DIR（用了 !MGPU_LOG_DIR! 之类请去掉），
#        否则本脚本按 run 分目录就失效了。
# ============================================================================
set -u

HERE=$(cd "$(dirname "$0")" && pwd)
MATRIX=${MGPU_MATRIX:-"$HERE/matrix.tsv"}
RUNS=${MGPU_LOG_ROOT:-"$HERE/../../logs/matrix"}
CONSUMER_CMD=${MGPU_CONSUMER_CMD:-"bench/98_harness_consumer.bat"}
HARNESS_CMD=${MGPU_HARNESS_CMD:-"bench/_fr_harness_run.bat"}
read -r -a CONSUMER_ARGV <<< "$CONSUMER_CMD"
read -r -a HARNESS_ARGV <<< "$HARNESS_CMD"
DURATION=${MGPU_RUN_SECS:-40}
WARMUP=${MGPU_WARMUP_SECS:-3}
DRY=0
ONLY=""

while [ $# -gt 0 ]; do
    case "$1" in
        --dry-run) DRY=1 ;;
        --duration) DURATION=$2; shift ;;
        --warmup) WARMUP=$2; shift ;;
        --only) ONLY=$2; shift ;;
        --runs) RUNS=$2; shift ;;
        -h|--help) sed -n '2,40p' "$0"; exit 0 ;;
        *) echo "[err] 未知参数：$1" >&2; exit 2 ;;
    esac
    shift
done

[ -f "$MATRIX" ] || { echo "[err] 找不到矩阵：$MATRIX" >&2; exit 2; }
if ! command -v taskkill >/dev/null 2>&1 && [ "$DRY" != "1" ]; then
    echo "[err] 当前不是 Windows/git-bash（没有 taskkill）；只能 --dry-run" >&2
    exit 2
fi

win_path() {
    if command -v cygpath >/dev/null 2>&1; then cygpath -w "$1"; else printf '%s' "$1"; fi
}

stop_proc() {   # $1 = exe 名；先优雅关，5s 后还在就 /F
    local exe=$1
    taskkill //IM "$exe" >/dev/null 2>&1 || true
    for _ in $(seq 1 10); do
        tasklist //FI "IMAGENAME eq $exe" 2>/dev/null | grep -qi "$exe" || return 0
        sleep 0.5
    done
    echo "  [warn] $exe 未在 5s 内退出 -> taskkill /F" >&2
    taskkill //F //IM "$exe" >/dev/null 2>&1 || true
}

run_one() {
    local tag=$1 proto=$2 pct=$3 envs=$4 exp=$5
    local dir="$RUNS/$tag"
    local applied=""

    # 清掉上一项/当前 shell 继承来的协议变量，保证每行从"干净默认"起算；
    # bat 内部的 set 仍可能覆盖（见 matrix.tsv 头注释），所以 lane 校验是最后一道.
    unset MGPU_TRANSPORT_MODE MGPU_TRANSPORT MGPU_MV_LANE MGPU_DP_LANE MGPU_UI_LANE \
          MGPU_MV_PROTO MGPU_DP_PROTO MGPU_UI_PROTO MGPU_FR_CODEC MGPU_MV_SCALE_PCT \
          MGPU_XM_SLOTS MGPU_MV_RAW 2>/dev/null || true

    echo "==== $tag  proto=$proto pct=$pct ${envs:-（默认）}  expect_lanes=$exp"
    if [ "$DRY" = "1" ]; then
        echo "  MGPU_LOG_DIR=$(win_path "$dir") MGPU_GAME_EXE=fr_harness.exe $envs \\"
        echo "    $HARNESS_CMD &   # 渲染卡"
        echo "  MGPU_LOG_DIR=$(win_path "$dir") MGPU_HOST_SOURCE=game MGPU_GAME_EXE=fr_harness.exe $envs \\"
        echo "    $CONSUMER_CMD &  # 显示卡；${DURATION}s 后优雅关闭"
        return 0
    fi

    rm -rf "$dir"; mkdir -p "$dir"
    MGPU_LOG_DIR=$(win_path "$dir")
    export MGPU_LOG_DIR
    export MGPU_GAME_EXE=fr_harness.exe
    export MGPU_HOST_SOURCE=game
    for kv in $envs; do
        export "${kv?}"
        applied="$applied ${kv%%=*}"
    done

    printf 'proto=%s\npct=%s\nenv=%s\nexpect_lanes=%s\nduration_s=%s\n' \
        "$proto" "$pct" "$envs" "$exp" "$DURATION" > "$dir/run_meta.txt"

    "${HARNESS_ARGV[@]}" >"$dir/harness_producer_console.log" 2>&1 &
    local hpid=$!
    sleep "$WARMUP"
    "${CONSUMER_ARGV[@]}" >"$dir/harness_consumer.log" 2>&1 &
    local cpid=$!

    sleep "$DURATION"

    stop_proc mgpu_vrr_host.exe     # 消费者先停：teardown/fence 清理能跑到
    stop_proc fr_harness.exe
    wait "$cpid" 2>/dev/null || true
    wait "$hpid" 2>/dev/null || true

    for n in $applied; do unset "$n"; done
    unset MGPU_LOG_DIR MGPU_GAME_EXE MGPU_HOST_SOURCE

    local np nc
    np=$(ls "$dir" | grep -c '^perf_producer.csv$' || true)
    nc=$(ls "$dir" | grep -c '^perf_consumer.csv$' || true)
    echo "  -> $dir (perf_producer=$np perf_consumer=$nc)"
    if [ "$nc" = "0" ]; then
        echo "  [warn] 没有 perf_consumer.csv：检查 MGPU_LOG_DIR 是否被 bat 覆盖、consumer 是否真跑起来" >&2
    fi
}

while IFS=$'\t' read -r tag proto pct envs exp; do
    tag=$(printf '%s' "$tag" | xargs)
    [ -z "$tag" ] && continue
    case "$tag" in \#*) continue ;; esac
    if [ -n "$ONLY" ] && [ "$ONLY" != "$tag" ]; then continue; fi
    envs=$(printf '%s' "${envs:-}" | xargs)
    [ "$envs" = "-" ] && envs=""
    exp=$(printf '%s' "${exp:-}" | xargs)
    run_one "$tag" "$proto" "$pct" "$envs" "$exp"
done < <(tr -s ' \t' '\t\t' < "$MATRIX" | grep -v '^[[:space:]]*#' | grep -v '^[[:space:]]*$')

echo
echo "全部完成。汇总：python3 tools/perf/summarize_matrix.py $RUNS --csv $RUNS/matrix.csv --md $RUNS/matrix.md"
