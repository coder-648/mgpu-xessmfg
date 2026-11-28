#!/usr/bin/env bash
# windows.jsonl 离线分析器的端到端自检（纯 Python，无外部依赖）。
#   tests/windows_analyze/run.sh
set -euo pipefail
cd "$(dirname "$0")/../.."
python3 tests/windows_analyze/check.py
