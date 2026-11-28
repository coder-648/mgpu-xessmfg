#!/usr/bin/env bash
# A7 死区的算术自检（纯 Python + 源码常量检查）。
#   tests/df_band/run.sh
set -euo pipefail
cd "$(dirname "$0")/../.."
python3 tests/df_band/check.py
