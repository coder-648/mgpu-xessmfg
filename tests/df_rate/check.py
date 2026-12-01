#!/usr/bin/env python3
"""df_rate_check.py 的自检：用合成的 windows.jsonl 钉住三条规则。

为什么用合成数据：这三条是**判据**（阈值 + 方向），真机数据只能验证"这一轮过没过"，
验证不了"判据本身对不对"。合成样本能精确构造"修好了 / 没修好 / 实验组"三种形状。

  A. 默认配置、pframe 关：src 只有 1、f_frame=0、探针相邻差 0.3 Hz -> PASS
  B. 上一轮那种坏样本：src=4、f_frame≈1.9×probe -> FAIL（两条原因都要出现）
  C. 实验组（--expect-pframe）：src=4 出现但越界样本 ≤3 -> PASS
  D. 换档偏多（0.3/s）：仍然 PASS，但要给出"偏多"提示；>0.5/s 才 FAIL
"""
import importlib.util
import json
import os
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
TOOL = os.path.join(ROOT, "dynamic_frame", "scripts", "df_rate_check.py")

_spec = importlib.util.spec_from_file_location("df_rate_check", TOOL)
rc = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(rc)

checks = 0
fails = 0


def check(cond, msg):
    global checks, fails
    checks += 1
    if not cond:
        fails += 1
    print("[ %s ] %s" % ("ok" if cond else "FAIL", msg))
    return cond


def write_run(stamp, rows):
    d = os.path.join(tmp, stamp)
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, "windows.jsonl"), "w") as f:
        for r in rows:
            f.write(json.dumps(r) + "\n")
    return os.path.join(d, "windows.jsonl")


def run(src, ff, probe, switches, n=100, k=3):
    rows = []
    for i in range(n):
        rows.append({"t_ms": i * 1000.0, "k": k, "K_pending": 2,
                     "K_f_cap_src": src, "K_f_free_frame_hz": ff,
                     "K_probe_free_hz": probe,
                     "K_k_switches": switches * i // max(1, n - 1),
                     "M5_hold1": 0, "M5_hold2": 0, "M5_hold3": 100, "M5_hold4": 0,
                     "M5_hold5p": 0, "M8_alt": 0,
                     "T3_pub_to_present_p50_us": 40000})
    return rows


tmp = tempfile.mkdtemp(prefix="df_rate_")

print("== A. 默认配置、pframe 关 ==")
p = write_run("20261129-100000", run(src=1, ff=0.0, probe=50.3, switches=0))
r = rc.analyse(p)
ok, why = rc.verdict(r, expect_pframe=False)
check(r["pframe_windows"] == 0, "src=1 -> pframe_windows=0")
check(ok and not why, "PASS 且无告警：%s" % why)
check(r["probe_step_hz"] < 2.0, "探针相邻差 %.2f Hz < 2（端点差分口径）" % r["probe_step_hz"])

print("== B. 上一轮那种坏样本：f_frame ~1.9x probe ==")
p = write_run("20261129-100100", run(src=4, ff=95.0, probe=50.0, switches=20))
r = rc.analyse(p)
ok, why = rc.verdict(r, expect_pframe=False)
check(not ok, "FAIL（默认配置里出现 src=4）")
check(r["pframe_violations"] > 0, "越界窗口 %d 个" % r["pframe_violations"])
check(r["pframe_ratio_p50"] > 1.5, "ratio p50 %.2f > 1.5" % r["pframe_ratio_p50"])
check(any("pframe" in w for w in why), "原因里点名 pframe：%s" % why)

print("== C. 实验组（--expect-pframe）：越界 ≤3 可接受 ==")
rows = run(src=4, ff=95.0, probe=50.0, switches=2, n=10)
for r0 in rows[3:]:                      # 硬闸门/整会话关闭之后回到 probe
    r0["K_f_cap_src"] = 1
    r0["K_f_free_frame_hz"] = 0.0
p = write_run("20261129-100150", rows)
r = rc.analyse(p)
ok, why = rc.verdict(r, expect_pframe=True)
check(ok, "exp 组 PASS（viol %d <= 3）" % r["pframe_violations"])

print("== D. 换档偏多 vs 过多 ==")
p = write_run("20261129-100200", run(src=1, ff=0.0, probe=50.0, switches=30, n=100))
r = rc.analyse(p)
ok, why = rc.verdict(r, expect_pframe=False)
check(ok and any("偏多" in w for w in why), "0.3/s：PASS 但提示偏多（%s）" % why)
p = write_run("20261129-100300", run(src=1, ff=0.0, probe=50.0, switches=80, n=100))
r = rc.analyse(p)
ok, _ = rc.verdict(r, expect_pframe=False)
check(not ok, "0.8/s：FAIL")

print("\n%d checks, %d failure(s)" % (checks, fails))
sys.exit(1 if fails else 0)
