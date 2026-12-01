#!/usr/bin/env bash
# R55（--df-beat）每批张数分配的算术自检。
#   tests/df_beat/run.sh
set -euo pipefail
cd "$(dirname "$0")/../.."
python3 tests/df_beat/check.py
