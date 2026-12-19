#!/usr/bin/env python3
"""T1：把 040_cadence.inc 的**呈现周期**纯函数抽出来编译，并与 sim.py 逐例对照。

v0.1.114：决策核（gear_round / cap_gear_pick / exact_pick）的对照移到
check_gear.py；这里只剩 `df_pace_period`（呈现节拍），它仍是"批间隔 -> 面板周期"
的唯一实现，值得继续防漂移。
"""
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
SRC = os.path.join(ROOT, "dynamic_frame", "modules", "040_cadence.inc")

checks = 0
fails = 0


def check(cond, msg):
    global checks, fails
    checks += 1
    if not cond:
        fails += 1
    print("[ %s ] %s" % ("ok" if cond else "FAIL", msg))


PACE_CASES = [
    ((0, 2.0, 60.0, 8.3333, 4.1667, 20.8333, False), 16.6667),
    ((0, 3.0, 40.0, 8.3333, 4.1667, 20.8333, False), 25.0000),
    ((0, 2.0, 60.0, 8.3333, 4.1667, 20.8333, True), 33.3333),
    # v0.1.149：**VRR 的周期也锚在面板网格上**（p = k*vblank），不再跟 1/f_in 走。
    #   v0.1.62 的 `p = 1/f_in` 假设输入率是自变量；但 credit 按 C/k 放行、
    #   g_game_in_ema 又是发布间隔（被 credit 塑形过）→ 自引用，环路可在
    #   [k*vmin, k*vmax] 内任意自洽（真机 k=2 落到 28 ms → 输出 71 fps）。
    ((1, 2.0, 60.0, 8.3333, 4.1667, 20.8333, False), 16.6667),   # p = k*vblank
    ((1, 2.0, 30.0, 8.3333, 4.1667, 20.8333, False), 16.6667),   # f_in 不再影响
    ((1, 3.0, 40.0, 8.3333, 4.1667, 20.8333, False), 25.0000),
    ((1, 4.0, 25.0, 8.3333, 4.1667, 20.8333, False), 33.3333),
    ((1, 2.0, 60.0, 8.3333, 8.3333, 20.8333, False), 16.6667),   # --df-vrr-min=120
    ((1, 3.0, 40.0, 8.3333, 8.3333, 20.8333, False), 25.0000),
    ((1, 2.0, 60.0, 8.3333, 4.1667, 0.0, False), 16.6667),       # auto vmax=48Hz
    ((1, 3.0, 40.0, 8.3333, 4.1667, 7.0, False), 21.0000),       # vmax 低 -> 夹到 k*vmax
    ((1, 2.0, 60.0, 8.3333, 4.1667, 20.8333, True), 33.3333),    # idle x2
]

def py_pace(mode, k, f_in, refresh, vmin, vmax, idle):
    """df_pace_period 的 Python 复述（同一套 VRR 窗口夹取）。"""
    if vmin <= 0.0:
        vmin = refresh
    if vmax <= 0.0:
        vmax = 1000.0 / 48.0
    if mode == 1:
        p = (k * refresh) if k >= 2.0 else refresh   # v0.1.149：面板网格
        if idle:
            p *= 2.0
        if k >= 2.0:
            p = max(k * vmin, min(k * vmax, p))
        else:
            p = max(vmin, min(vmax, p))
        return p
    p = (k * refresh) if k >= 2.0 else refresh
    return p * 2.0 if idle else p


CXX = shutil.which("g++") or shutil.which("c++") or shutil.which("clang++")


def extract_pace():
    src = open(SRC, encoding="utf-8", errors="ignore").read()
    start = src.index("static inline double df_pace_period(")
    open_idx = src.index("{", start)
    depth = 0
    for i in range(open_idx, len(src)):
        if src[i] == "{":
            depth += 1
        elif src[i] == "}":
            depth -= 1
            if depth == 0:
                return src[start:i + 1]
    raise SystemExit("df_pace_period body not closed")


print("== A. 抽取与自检 ==")
block = extract_pace()
check("df_pace_period" in block and "g_df_" not in block,
      "抽到 df_pace_period（%d 行，无全局依赖）" % len(block.splitlines()))

print("== B. 与 sim.py 的 Python 实现逐例一致 ==")
for i, (args, want) in enumerate(PACE_CASES, 1):
    got = py_pace(*args)
    check(abs(got - want) < 0.01, "pace #%02d sim -> %.4f（期望 %.4f）" % (i, got, want))

if CXX is None:
    print("[skip] 没有 C++ 编译器")
    print("\n%d checks, %d failure(s)" % (checks, fails))
    sys.exit(1 if fails else 0)

print("== C. 真代码编译与逐例对照 ==")
lines = []
for i, (a, _w) in enumerate(PACE_CASES):
    lines.append('    printf("V %%d %%.6f\\n", %d, df_pace_period(%d, %.10g, %.10g,'
                 ' %.10g, %.10g, %.10g, %s));'
                 % (i, a[0], a[1], a[2], a[3], a[4], a[5],
                    "true" if a[6] else "false"))
harness = ("#include <cstdio>\n#include <cmath>\ntypedef unsigned int UINT;\n"
           + block + "\nint main() {\n" + "\n".join(lines) + "\n    return 0;\n}\n")

tmp = tempfile.mkdtemp(prefix="df_pace_")
try:
    cpp = os.path.join(tmp, "pace.cpp")
    exe = os.path.join(tmp, "pace")
    open(cpp, "w", encoding="utf-8").write(harness)
    cp = subprocess.run([CXX, "-std=c++17", "-Wall", "-Wextra", "-o", exe, cpp],
                        capture_output=True, text=True)
    check(cp.returncode == 0, "真代码编译通过（%s）" % os.path.basename(CXX))
    if cp.returncode != 0:
        print(cp.stderr[:2000])
        print("\n%d checks, %d failure(s)" % (checks, fails))
        sys.exit(1)
    out = subprocess.run([exe], capture_output=True, text=True).stdout
    got = {}
    for line in out.splitlines():
        t = line.split()
        if t and t[0] == "V":
            got[int(t[1])] = float(t[2])
    for i, (_a, want) in enumerate(PACE_CASES):
        g = got.get(i)
        check(g is not None and abs(g - want) < 0.01,
              "pace #%02d C++ -> %s（期望 %.4f）" % (i + 1, g, want))
finally:
    shutil.rmtree(tmp, ignore_errors=True)

print("\n%d checks, %d failure(s)" % (checks, fails))
sys.exit(1 if fails else 0)
