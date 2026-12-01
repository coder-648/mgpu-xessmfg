#!/usr/bin/env bash
# 控制回路沙盒的自检（纯 Python，无外部依赖，不启动任何进程）。
#   tests/df_sandbox/run.sh
set -euo pipefail
cd "$(dirname "$0")/../.."
python3 tests/df_sandbox/check.py
