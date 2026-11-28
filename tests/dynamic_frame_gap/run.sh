#!/usr/bin/env bash
# dynamic_frame A1/A8（publication gap -> history reset / rate-sample exclusion）的纯计算仿真。
#   tests/dynamic_frame_gap/run.sh
set -euo pipefail
cd "$(dirname "$0")/../.."
out="${TMPDIR:-/tmp}/mgpu_df_gap_sim"
g++ -std=c++17 -O2 -Wall -Wextra -I dynamic_frame/include \
    tests/dynamic_frame_gap/sim.cpp -o "$out"
"$out"
