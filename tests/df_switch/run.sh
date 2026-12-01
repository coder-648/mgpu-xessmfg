#!/usr/bin/env bash
# df_switch.py 的自检（纯 Python，合成 windows/events/frames，无外部依赖）。
#   tests/df_switch/run.sh
set -euo pipefail
cd "$(dirname "$0")/../.."
python3 tests/df_switch/check.py
