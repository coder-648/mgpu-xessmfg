#!/usr/bin/env python3
"""校验 mgpu_shared.h 是否与我们这份 include/ 需要的 DfSync 字段一致。

用法：
    python3 scripts/check_mgpu_shared.py <path-to-mgpu_shared.h>

检查项（缺一个就说明共享协议比 include/ 旧，必须换头文件，不能靠补丁）：
    DfSync 字段：df_lim_k, cap_max_hz, df_credit_flags, df_credit_inflight,
                 df_credit_stall, df_credit_wait_us, df_presented_seq,
                 df_presented_qpc, hs_req, hs_ack, hs_action, hs_k_init
    DfSync 的 pace 子结构：valid, state, k, k_target, refresh_hz
    常量：kDfAckEvent, kDfCreditPresented, kDfPaceClockValid, kDfSyncBytes
    布局：static_assert(sizeof(DfSync) <= kDfSyncBytes) 仍在
"""
import re
import sys

FIELDS = [
    "df_lim_k", "cap_max_hz",
    "df_credit_flags", "df_credit_inflight", "df_credit_stall", "df_credit_wait_us",
    "df_presented_seq", "df_presented_qpc",
    "hs_req", "hs_ack", "hs_action", "hs_k_init",
]
CONSTS = ["kDfAckEvent", "kDfCreditPresented", "kDfPaceClockValid", "kDfSyncBytes"]


def main() -> int:
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    path = sys.argv[1]
    try:
        src = open(path, "r", encoding="utf-8", errors="replace").read()
    except OSError as e:
        print(f"[FAIL] 读不到 {path}: {e}")
        return 2

    # 类型也必须对：README/51 里已按调用点反推（u64 = seq/qpc，其余 u32）
    TYPES = {
        "df_presented_seq": "uint64_t", "df_presented_qpc": "uint64_t",
        "df_lim_k": "uint32_t", "cap_max_hz": "uint32_t",
        "df_credit_flags": "uint32_t", "df_credit_inflight": "uint32_t",
        "df_credit_stall": "uint32_t", "df_credit_wait_us": "uint32_t",
        "hs_req": "uint32_t", "hs_ack": "uint32_t",
        "hs_action": "uint32_t", "hs_k_init": "uint32_t",
    }
    missing = [f for f in FIELDS if not re.search(r"\b" + f + r"\b", src)]
    wrong = []
    for f, t in TYPES.items():
        if not re.search(r"\b" + t + r"\s+" + f + r"\s*;", src):
            wrong.append(f"{f}!={t}")
    missing_const = [c for c in CONSTS if c not in src]
    has_assert = "sizeof(DfSync) <= kDfSyncBytes" in src
    pace_ok = all(re.search(r"\b" + k + r"\s*;", src) for k in
                  ("valid", "state", "k_target", "refresh_hz"))

    print(f"file: {path}")
    print(f"  DfSync 字段   : {'OK' if not missing else 'MISSING ' + ', '.join(missing)}")
    print(f"  字段类型      : {'OK' if not wrong else 'WRONG ' + ', '.join(wrong)}")
    print(f"  常量          : {'OK' if not missing_const else 'MISSING ' + ', '.join(missing_const)}")
    print(f"  pace 子结构   : {'OK' if pace_ok else '缺 k_target/refresh_hz/state/valid 之一'}")
    print(f"  4 KiB 断言    : {'OK' if has_assert else 'MISSING static_assert'}")
    ok = not missing and not wrong and not missing_const and has_assert and pace_ok
    print("[PASS] 这份头文件可以用" if ok else "[FAIL] 这份头文件版本偏旧，需要换成与 include/ 同版本的")
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
