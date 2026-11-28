#!/usr/bin/env bash
# A1 裁决（输出侧）的算术自检 + 源码常量检查。
#   tests/df_judge/run.sh
set -euo pipefail
cd "$(dirname "$0")/../.."
python3 tests/df_judge/check.py
