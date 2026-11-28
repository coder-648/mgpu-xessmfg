#!/usr/bin/env bash
# 输出节奏度量（q_meas / CV / 交替 / 游程 / 预算守恒）的纯计算仿真。
#   tests/dynamic_frame_stats/run.sh
set -euo pipefail
cd "$(dirname "$0")/../.."
out="${TMPDIR:-/tmp}/mgpu_df_stats_sim"
g++ -std=c++17 -O2 -Wall -Wextra -I dynamic_frame/include \
    tests/dynamic_frame_stats/sim.cpp -o "$out"
"$out"
