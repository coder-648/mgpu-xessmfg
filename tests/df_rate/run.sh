#!/usr/bin/env bash
# df_rate_check.py 的自检（纯 Python，合成 windows.jsonl，无外部依赖）。
#   tests/df_rate/run.sh
set -euo pipefail
cd "$(dirname "$0")/../.."
python3 tests/df_rate/check.py
