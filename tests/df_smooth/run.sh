#!/usr/bin/env bash
# 平滑度度量工具的自检（纯 Python，读合成 trace）。
#   tests/df_smooth/run.sh
set -euo pipefail
cd "$(dirname "$0")/../.."
python3 tests/df_smooth/check.py
