#!/usr/bin/env bash
# ============================================================================
#  mgpu_xessmfg / scripts / check_forbidden.sh   （P0-2 禁止清单检查）
#
#  发布树里不允许出现的历史残留形态（命中即 FAIL）：
#    1) `getenv("MGPU_...") != nullptr` 值判断（20.3：=0 也会被当成开）；
#    2) 第二 k 控制器 / 第二协议：--dyn-mfg / --interp-auto / --interp-cadence /
#       --df-beat / stream_auto / xefg_dynamic_count；
#    3) 协议里出现 `ready` 字段（12.4：就绪只看 published + fence）；
#    4) 发布路径运行时 D3DCompile（必须走构建期 CSO；仅 MGPU_DEV_D3DCOMPILE 允许）。
# ============================================================================
set -u
cd "$(dirname "$0")/.." || exit 2
fail=0

scan() {
  local pattern="$1"; shift
  local why="$1"; shift
  local hits
  hits=$(grep -rnE "$pattern" "$@" 2>/dev/null | grep -v '^scripts/check_forbidden.sh' | head -5)
  if [ -n "$hits" ]; then
    echo "[FAIL] $why"
    echo "$hits" | sed 's/^/        /'
    fail=1
  fi
}

# 1) getenv 值判断（只允许 env_flag_value/ini_bool 等显式解析）
scan 'getenv\("MGPU_[A-Za-z_]+"\)[[:space:]]*!=[[:space:]]*nullptr' \
     'getenv(...) != nullptr 值判断（应改用 env_flag_value/ini）' \
     src include tools

# 2) 第二控制器 / 第二协议
hits=$(grep -rnE 'dyn-mfg|interp-auto|interp-cadence|df-beat|stream_auto|xefg_dynamic_count' \
         src include tools scripts 2>/dev/null | grep -v 'check_forbidden.sh' | grep -v 'k owner=df' | head -5)
if [ -n "$hits" ]; then
  echo "[FAIL] 第二控制器/第二协议残留"
  echo "$hits" | sed 's/^/        /'
  fail=1
fi

# 3) 协议里的 ready 字段
if grep -nE '^[[:space:]]*(uint32_t|uint64_t|bool|int)[[:space:]]+ready[[:space:]]*[;=]' include/mgpu/transport/xm_protocol.h >/dev/null 2>&1; then
  echo "[FAIL] xm_protocol.h 出现 ready 字段（协议只认 published + fence）"
  grep -nE '^[[:space:]]*(uint32_t|uint64_t|bool|int)[[:space:]]+ready[[:space:]]*[;=]' include/mgpu/transport/xm_protocol.h | sed 's/^/        /'
  fail=1
fi

# 4) 发布路径的运行时编译：只允许集中在 shader_cso_win.cpp（且必须被 dev 开关包住）
hits=$(grep -rln 'D3DCompile(' src include 2>/dev/null | grep -v 'src/fg/shader_cso_win.cpp' || true)
if [ -n "$hits" ]; then
  echo "[FAIL] 除 shader_cso_win.cpp 外仍有 D3DCompile（应改构建期 CSO）"
  echo "$hits" | sed 's/^/        /'
  fail=1
fi
if [ -f src/fg/shader_cso_win.cpp ] && ! grep -q 'MGPU_DEV_D3DCOMPILE' src/fg/shader_cso_win.cpp; then
  echo "[FAIL] shader_cso_win.cpp 的 D3DCompile 未被 MGPU_DEV_D3DCOMPILE 包住"
  fail=1
fi

if [ "$fail" -eq 0 ]; then
  echo "[OK] 禁止清单检查通过（无第二控制器/第二协议/ready/运行时编译残留）"
fi
exit "$fail"
