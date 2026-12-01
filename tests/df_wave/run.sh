#!/usr/bin/env bash
# df_wave.py 的自检（纯 Python，合成 metrics，无外部依赖、不启动进程）。
#   tests/df_wave/run.sh
set -euo pipefail
cd "$(dirname "$0")/../.."
python3 tests/df_wave/check.py
