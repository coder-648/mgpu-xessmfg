#!/usr/bin/env bash
# df_*.bat 的结构静态检查（纯 Python，不启动任何进程）。
#   tests/df_scripts/run.sh
set -euo pipefail
cd "$(dirname "$0")/../.."
python3 tests/df_scripts/check.py
