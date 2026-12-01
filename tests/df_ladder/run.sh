#!/usr/bin/env bash
# 画质阶梯（f_q 的 L1/L2）的自检：源码常量 + 状态机仿真 + 真代码编译（有 g++ 时）。
#   tests/df_ladder/run.sh
set -euo pipefail
cd "$(dirname "$0")/../.."
python3 tests/df_ladder/check.py
python3 tests/df_ladder/check_compile.py
