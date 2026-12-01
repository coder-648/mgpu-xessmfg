#!/usr/bin/env python3
"""P3：用真机 `windows.jsonl` 回放 R16–R18 控制器（反事实）。

windows.jsonl 每秒一行，含 `k`（实际应用的倍率）、`I_game_ms`（输入间隔 EMA）、
`K_f_cap_hz`（当拍决策用的 f_cap）、`K_bp_wait_us`（生产者 credit 等待）。这里把
它们映射成控制器的**实测输入**：

    f_est  = 1000 / I_game_ms
    wait   = K_bp_wait_us * 1e-3 * f_est
    out    = min(R, k * f_est)          # 无 per-window 输出字段时的代理
    probe  = K_f_cap_hz                 # 反事实：把记录到的 f_cap 当作证据

所以它是"**如果新控制器看到同样的输入证据，它会怎么决策**"，不是复现旧决策。
分歧（`k_new != 记录 k`）就是新规则与旧行为不同之处，供真机验收前先看一眼。

用法：
    python3 tests/df_cap/replay.py <collect_dir 或 windows.jsonl> [--start-k 3]
"""
import argparse
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import sim as _model  # noqa: E402


def load_rows(path):
    if os.path.isdir(path):
        path = os.path.join(path, "windows.jsonl")
    rows = []
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            try:
                rows.append(json.loads(line))
            except ValueError:
                continue
    rows.sort(key=lambda r: float(r.get("t_ms", 0) or 0))
    return rows


def _num(row, key, default=0.0):
    try:
        v = row.get(key, default)
        return float(v) if v is not None else default
    except (TypeError, ValueError):
        return default


def replay(rows, start_k=3, probe_ttl_ms=45000, **ctl_kw):
    ctl = _model.Controller(probe_ttl_ms=probe_ttl_ms, **ctl_kw)
    k = int(start_k)
    decisions = []
    divergences = 0
    for i, r in enumerate(rows):
        t = _num(r, "t_ms", i * 1000.0)
        rec = int(round(_num(r, "k", 0.0)))
        f_cap = _num(r, "K_f_cap_hz", 0.0)
        i_game = _num(r, "I_game_ms", 0.0)
        f_est = (1000.0 / i_game) if i_game > 0.5 else 0.0
        bp = _num(r, "K_bp_wait_us", 0.0)
        wait = (bp * 1e-3 * f_est) if f_est > 1.0 else -1.0
        out_now = (min(ctl.c_hz, k * f_est) if f_est > 1.0 else -1.0)
        probes = [(t, f_cap)] if f_cap > 1.0 else []
        measured = {
            "f_est": f_est,
            "wait": wait,
            "out_now": out_now,
            "probe_disturbed": False,
            "consumer_ok": True,
            "cost_ok": True,
        }
        k_new = ctl.tick(t, k, None, probes, measured)
        decisions.append({"t_ms": t, "recorded_k": rec, "new_k": k_new})
        if rec and k_new != rec:
            divergences += 1
        k = k_new
    return {
        "rows": len(rows),
        "final_k": k,
        "switches": ctl.switches,
        "divergences": divergences,
        "trials": [e for kind, e in ctl.events if kind == "trial"],
        "decisions": decisions,
    }


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("path")
    ap.add_argument("--start-k", type=int, default=3)
    args = ap.parse_args()
    rows = load_rows(args.path)
    r = replay(rows, start_k=args.start_k)
    out = {k: v for k, v in r.items() if k != "decisions"}
    out["divergent_at_s"] = [round(d["t_ms"] / 1000.0, 1)
                             for d in r["decisions"] if d["recorded_k"] and
                             d["new_k"] != d["recorded_k"]][:20]
    print(json.dumps(out, ensure_ascii=False, indent=2))


if __name__ == "__main__":
    main()
