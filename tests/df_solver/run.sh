#!/usr/bin/env bash
# 清装求解器的自检（纯 Python，无 numpy 依赖）。
#   tests/df_solver/run.sh
set -euo pipefail
cd "$(dirname "$0")/../.."
python3 tests/df_solver/check.py
