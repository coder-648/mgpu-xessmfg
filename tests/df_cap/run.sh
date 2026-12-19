#!/usr/bin/env bash
# R16（可达速率 / 能力区间 / epoch）的离线测试：T0 结构 + T1 真代码编译 + T2 时间轴 + T3 契约。
#   tests/df_cap/run.sh
set -euo pipefail
cd "$(dirname "$0")/../.."
python3 tests/df_cap/check_compile.py
python3 tests/df_cap/check_gear.py
python3 tests/df_cap/check.py
