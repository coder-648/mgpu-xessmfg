#!/usr/bin/env bash
# ============================================================================
#  mgpu_xessmfg / scripts / check_old_copies.sh
#
#  G0 门禁：发布树里不得再出现旧仓（dynamic_frame / lock_frame）源码副本。
#  允许的例外只有 ABI 契约头：third_party/mgpu_contract/{mgpu_fg_api,mgpu_producer_api}.h
#
#  用法：bash scripts/check_old_copies.sh        # 0 = 通过
#  可接 CI，也可被 build 脚本在打包前调用。
# ============================================================================
set -u
cd "$(dirname "$0")/.." || exit 2

fail=0

# 1) P0-4 清理后，旧目录不能再存在
if [ -e producer/faker_fg ]; then
  echo "[FAIL] producer/faker_fg 仍存在（P0-4 要求删除旧仓副本）"
  fail=1
fi

# 2) 这 25 个文件名不得以“实现”形式出现在允许目录以外
#    例外：./shaders/marker.hlsl 是本工程自有实现（与旧仓不同 md5），
#    旧仓的 7 个 HLSL 在 producer/faker_fg/shaders/ 下已随目录一起删除。
residue=(
  backend_xefg.cpp faker_fg.cpp fg_swapchain_hooks.cpp mv_resample.cpp nvapi_arch.cpp
  passes.cpp producer_link.cpp provider.cpp proxy_dxgi.cpp proxy_ffx.cpp proxy_kernel.cpp
  proxy_ngx.cpp proxy_nvngx.cpp proxy_streamline.cpp unity.cpp fg_internal.h fg_swapchain.h
  fakerFG.def
  hud_copy.hlsl hudless_compare.hlsl hudless_to_pq.hlsl mv_resample.hlsl
  render_ui.hlsl render_ui_pm.hlsl
)

for name in "${residue[@]}"; do
  hits=$(find . -type f -name "$name" \
           -not -path './build*/*' -not -path './dist/*' -not -path './.git/*' \
           -not -path './third_party/*' 2>/dev/null)
  if [ -n "$hits" ]; then
    echo "[FAIL] 旧仓副本残留：$name"
    echo "$hits" | sed 's/^/        /'
    fail=1
  fi
done

# 2b) 若本机存在旧仓，做逐字节比对（CI 上通常没有旧仓，跳过）
OLD_FG="${MGPU_OLD_REPO:-$HOME/m_local/mgpu/dynamic_frame}/faker_fg"
if [ -d "$OLD_FG" ]; then
  for f in "$OLD_FG"/*; do
    b=$(basename "$f")
    case "$b" in mgpu_fg_api.h) continue ;; esac   # ABI 契约头允许逐字保留
    case "$b" in *.cpp|*.h|*.hlsl)
      if [ -f "shaders/$b" ] && cmp -s "$f" "shaders/$b"; then
        echo "[FAIL] shaders/$b 与旧仓逐字相同"
        fail=1
      fi
      ;;
    esac
  done
fi

# 3) ABI 契约头必须存在且只有这两个（P0-4 迁移结果）
for h in third_party/mgpu_contract/mgpu_fg_api.h third_party/mgpu_contract/mgpu_producer_api.h; do
  if [ ! -f "$h" ]; then
    echo "[FAIL] 缺少 ABI 契约头：$h"
    fail=1
  fi
done

if [ "$fail" -eq 0 ]; then
  echo "[OK] 无旧仓源码副本；ABI 契约头位于 third_party/mgpu_contract/"
fi
exit "$fail"
