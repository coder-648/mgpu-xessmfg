#!/usr/bin/env python3
"""df_switch.py 的自检：用三份*同源*的合成文件钉住"切档代价"的算法。

为什么用合成数据：切档分析是**对齐三个文件**（windows/events/frames）的算术。真机数据
只能验证"这一次是多少"，验证不了"算得对不对"——尤其这次刚修过一个真实的坑：
`frames.jsonl` 的 t_ms 曾经是 QPC 自开机时间，与 windows/events 不同源（差 12,000,000），
于是逐批数据根本无法按事件对齐。自检里两种情况都要覆盖。

  A. 同源 + 一次 3->2：alt 前后、hold 前后、pending、逐批 out_vb 与 first_clean
  B. 不同源：逐批部分跳过并给出行内告警（frame_epoch_ok = False）
  C. K_interp_call_us：p50/max 汇总
"""
import importlib.util
import json
import os
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
TOOL = os.path.join(ROOT, "dynamic_frame", "scripts", "df_switch.py")

_spec = importlib.util.spec_from_file_location("df_switch", TOOL)
sw = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(sw)

checks = 0
fails = 0


def check(cond, msg):
    global checks, fails
    checks += 1
    if not cond:
        fails += 1
    print("[ %s ] %s" % ("ok" if cond else "FAIL", msg))
    return cond


def write(d, windows, events, frames, call_us=0):
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, "windows.jsonl"), "w") as f:
        for r in windows:
            f.write(json.dumps(r) + "\n")
    with open(os.path.join(d, "events.jsonl"), "w") as f:
        for r in events:
            f.write(json.dumps(r) + "\n")
    if frames is not None:
        with open(os.path.join(d, "frames.jsonl"), "w") as f:
            for r in frames:
                f.write(json.dumps(r) + "\n")


def win(t, k, alt, hold3=40, call_us=0):
    return {"t_ms": t * 1000.0, "k": k, "M5_hold1": 0, "M5_hold2": 0,
            "M5_hold3": hold3, "M5_hold4": 0, "M5_hold5p": 0,
            "M8_alt": alt, "K_interp_call_us": call_us}


tmp = tempfile.mkdtemp(prefix="df_switch_")

print("== A. 同源数据：一次 3->2 ==")
windows = [win(t, 3, 1.0) for t in range(0, 10)] + [win(t, 2, 6.0) for t in range(10, 20)]
windows[3]["K_interp_call_us"] = 800       # 模拟一次 800 us 的换倍率调用
events = [{"t_ms": 9500.0, "kind": "decision", "pending": 2.0, "k": 3},
          {"t_ms": 10000.0, "kind": "k_switch", "why": "3->2", "v": 2.0}]
frames = [{"t_ms": 10000.0 + i * 20.0, "k": 2, "out_vb": v, "phase": 0.5, "emitted": 2}
          for i, v in enumerate([3, 3, 2, 2, 2, 2])]
d = os.path.join(tmp, "a_same_epoch")
write(d, windows, events, frames, call_us=800)
r = sw.analyse(d, 1.5)
check(r["frame_epoch_ok"], "同源 -> frame_epoch_ok")
check(len(r["switches"]) == 1, "识别 1 次切档")
s = r["switches"][0]
check(s["from_k"] == 3 and s["to_k"] == 2, "3->2")
check(abs(s["alt_before"] - 1.0) < 1e-6 and abs(s["alt_after"] - 6.0) < 1e-6,
      "alt 前 %.1f / 后 %.1f" % (s["alt_before"], s["alt_after"]))
check(abs((s["pending"] or -1) - 2.0) < 1e-6, "pending 取切换前最近一条 decision：%s" % s["pending"])
check(s["first_clean"] == 3, "3 批后连续正确（out_vb 3,3,2,2,2）：%s" % s["first_clean"])
check(r["call_us_max"] == 800, "SetNumInterpolatedFrames 800us 进汇总：%s" % r["call_us_max"])

print("== B. 不同源（<=0.1.12）：逐批跳过 ==")
frames_bad = [{"t_ms": 12218140.0 + i * 20.0, "k": 2, "out_vb": 2, "phase": 0.5, "emitted": 2}
              for i in range(6)]
d = os.path.join(tmp, "b_epoch_mismatch")
write(d, windows, events, frames_bad)
r = sw.analyse(d, 1.5)
check(not r["frame_epoch_ok"], "不同源 -> frame_epoch_ok=False")
check(r["frames"] == 0, "逐批部分被跳过")
check(r["switches"][0]["batches"] == [], "没有编造 out_vb")

print("== C. 无 frames.jsonl 也不能崩 ==")
d = os.path.join(tmp, "c_no_frames")
write(d, windows, events, None)
r = sw.analyse(d, 1.5)
check(r["frames"] == 0 and len(r["switches"]) == 1, "只有 windows/events 也能出记录")

print("\n%d checks, %d failure(s)" % (checks, fails))
sys.exit(1 if fails else 0)
