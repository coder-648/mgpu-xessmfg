#!/usr/bin/env bash
# A5 按档位失败记忆的算术自检。
#   tests/df_steps/run.sh
set -euo pipefail
cd "$(dirname "$0")/../.."
python3 tests/df_steps/check.py
