#!/usr/bin/env python3
"""T1：把 `040_cadence.inc` 的纯函数原文抽出来编译，并与 `sim.py` 逐例对照。

为什么值得：`sim.py` 复述了同一套规则，能验证"时间轴上的行为"，但复述本身可能和
C++ 漂移。这里不复制一行逻辑——直接把源码块嵌进桩里编译，再把同一张用例表喂给
两边：任何一侧改了、另一侧没改，都会在这里失败。

没有 g++/c++/clang++ 时跳过编译部分（sim 对照照跑，不算失败）。
"""
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
SRC = os.path.join(ROOT, "dynamic_frame", "modules", "040_cadence.inc")
sys.path.insert(0, HERE)
import sim  # noqa: E402

checks = 0
fails = 0


def check(cond, msg):
    global checks, fails
    checks += 1
    if not cond:
        fails += 1
    print("[ %s ] %s" % ("ok" if cond else "FAIL", msg))


# (state, pframe, probe_fresh, probe_f, median, we_limit, f_est, ticks,
#  cap_hold, f_avail, gpu) -> (f, src)
PICK_CASES = [
    ((0, 0.0, True, 60.0, False, False, 50.0, 0, True, 0.0, 0.0), (0.0, 0)),
    ((1, 0.0, True, 60.0, False, False, 50.0, 0, True, 0.0, 0.0), (60.0, 1)),
    ((1, 0.0, True, 60.0, True, False, 50.0, 3, True, 0.0, 0.0), (50.0, 5)),
    ((1, 0.0, True, 60.0, True, False, 50.0, 3, False, 0.0, 0.0), (60.0, 1)),
    ((2, 0.0, True, 60.0, True, True, 40.0, 0, True, 0.0, 0.0), (60.0, 1)),
    ((3, 0.0, True, 60.0, True, False, 50.0, 0, True, 0.0, 0.0), (50.0, 2)),
    ((1, 62.0, True, 60.0, True, False, 50.0, 0, True, 0.0, 0.0), (62.0, 4)),
    ((1, 0.0, True, 60.0, True, False, 50.0, 0, True, 0.0, 55.0), (55.0, 3)),
    ((1, 0.0, False, 0.0, False, False, 50.0, 0, True, 0.0, 0.0), (0.0, 0)),
    ((1, 0.0, True, 60.0, True, False, 40.0, 0, True, 50.0, 0.0), (50.0, 5)),
    ((1, 0.0, True, 60.0, True, False, 40.0, 0, False, 50.0, 0.0), (60.0, 1)),
    ((1, 0.0, True, 60.0, True, False, 50.0, 0, True, 59.0, 0.0), (60.0, 1)),
]

BAND_CASES = [
    ((3, 50.0, 56.0), 0),
    ((3, 59.0, 62.0), 1),
    ((3, 29.0, 30.0), 2),
    ((2, 60.0, 62.0), 0),
    ((3, 58.8, 58.8), 1),      # 2×58.8 = 0.98R，边界取等
    ((3, 38.8, 38.8), 0),      # 3×38.8 = 0.97R，严格小于不成立
]

APPLY_CASES = [
    ((3, 2, 3), 3),            # kmax 挡住 k+1
    ((3, 1, 4), 2),
    ((2, 1, 4), 2),            # kb>2 才允许 k-1
]

# (k, own, c_hz, kmax, up_blocked, down_blocked, lock_escape) -> (k, action)
AIMD_CASES = [
    ((2, 120.0, 100.0, 122.4, 120.0, 4, False, False), (2, 0)),   # 满 -> 不动
    ((2, 100.0, 100.0, 122.4, 120.0, 4, False, False), (3, 1)),   # 深缺口 -> 升
    ((3, 120.0, 90.0, 122.4, 120.0, 4, False, False), (2, 2)),    # 有余量 -> 降
    ((3, 120.0, 62.0, 122.4, 120.0, 4, False, False), (2, 2)),    # own 62 >= 59.9 -> 降
    ((3, 120.0, 59.0, 122.4, 120.0, 4, False, False), (3, 0)),    # own 59 < 59.95（含 3% 余量）-> 不降
    ((3, 100.0, 90.0, 122.4, 120.0, 4, True, False), (3, 0)),     # 升档被挡
    ((3, 120.0, 90.0, 122.4, 120.0, 4, False, True), (3, 0)),     # 降档被封
    ((4, 95.0, 90.0, 122.4, 120.0, 4, False, False), (4, 0)),     # kmax 天花板
    ((2, 0.0, 0.0, 122.4, 120.0, 4, False, False), (2, 0)),       # 还没测量
]

# (mode, k, f_in, refresh, vmin, vmax, idle) -> period_ms
PACE_CASES = [
    ((0, 2.0, 60.0, 8.3333, 4.1667, 20.8333, False), 16.6667),
    ((0, 3.0, 40.0, 8.3333, 4.1667, 20.8333, False), 25.0000),
    ((0, 2.0, 60.0, 8.3333, 4.1667, 20.8333, True), 33.3333),
    # v0.1.62（R59）：vrr 的周期是**输入间隔** 1000/f_in（一批 = 一个输入间隔），
    # VRR 窗口按**单帧**周期 p/k 夹取 -> p ∈ [k*vmin, k*vmax]。
    # 旧实现是 1000/(k*f_in)，只有上面这些值的一半（k 倍超供）。
    ((1, 2.0, 60.0, 8.3333, 4.1667, 20.8333, False), 16.6667),   # 16.67，在 [8.33,41.67] 内
    ((1, 2.0, 30.0, 8.3333, 4.1667, 20.8333, False), 33.3333),   # 33.33
    ((1, 2.0, 10.0, 8.3333, 4.1667, 20.8333, False), 41.6667),   # 100 -> 夹到 k*vmax
    ((1, 3.0, 40.0, 8.3333, 4.1667, 20.8333, False), 25.0000),   # 25.0，p/k = 8.33 = 面板 120
    ((1, 3.0, 50.0, 8.3333, 4.1667, 20.8333, False), 20.0000),   # vmin=240 Hz -> 20 合法
    ((1, 3.0, 50.0, 8.3333, 8.3333, 20.8333, False), 25.0000),   # --df-vrr-min=120 -> 夹到 25（不放行 150 Hz）
    ((1, 3.0, 25.0, 8.3333, 8.3333, 20.8333, False), 40.0000),   # 40 ms -> p/k = 13.3 = 75 Hz
    ((1, 3.0, 15.0, 8.3333, 8.3333, 20.8333, False), 62.5000),   # 66.7 -> 夹到 k*vmax（不低于 48 Hz）
    ((1, 3.0, 35.0, 8.3333, 8.3333, 20.8333, False), 28.5714),   # 28.57，p/k = 9.52 = 105 Hz
    # v0.1.66（R63）：窗口哨兵 0 = auto。vmin 跟随当前面板刷新率（这里的 refresh 就是
    # 120 Hz），vmax 固定 48 Hz —— 因此默认值在任何面板上都成立，不再需要 --df-vrr-min。
    ((1, 3.0, 40.0, 8.3333, 0.0, 20.8333, False), 25.0000),   # auto vmin=120 Hz -> 25.0
    ((1, 3.0, 50.0, 8.3333, 0.0, 20.8333, False), 25.0000),   # 20.0 被 auto vmin 夹到 25
    ((1, 3.0, 25.0, 8.3333, 0.0, 20.8333, False), 40.0000),   # 40 落在 [25, 62.5]
    ((1, 2.0, 10.0, 8.3333, 4.1667, 0.0, False), 41.6667),    # auto vmax=48 Hz -> k*vmax
]

CXX = shutil.which("g++") or shutil.which("c++") or shutil.which("clang++")


def extract_block():
    src = open(SRC, encoding="utf-8", errors="ignore").read()
    start = src.index("struct DfCapPick")
    anchor = src.index("static inline UINT df_band_apply")
    open_idx = src.index("{", src.index("df_band_apply", anchor))
    depth = 0
    end = None
    for i in range(open_idx, len(src)):
        if src[i] == "{":
            depth += 1
        elif src[i] == "}":
            depth -= 1
            if depth == 0:
                end = i + 1
                break
    return src[start:end]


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


def extract_aimd():
    src = open(SRC, encoding="utf-8", errors="ignore").read()
    start = src.index("struct DfAimdOut")
    open_idx = src.index("{", src.index("df_aimd_pick", start))
    depth = 0
    for i in range(open_idx, len(src)):
        if src[i] == "{":
            depth += 1
        elif src[i] == "}":
            depth -= 1
            if depth == 0:
                return src[start:i + 1]
    raise SystemExit("df_aimd_pick body not closed")


print("== A. 抽取与自检 ==")
block = extract_block()
check("struct DfCapPick" in block and "df_pick_f_cap" in block and
      "df_band_pick" in block and "df_band_apply" in block,
      "抽到四个纯函数（%d 行）" % len(block.splitlines()))
check("g_df_" not in block, "纯函数不引用任何全局状态")
check("if (state == 0)" in block and "src = 5" in block,
      "S0 短路与 capped 分支都在原文里")
pace_block = extract_pace()
check("df_pace_period" in pace_block and "g_df_" not in pace_block,
      "抽到 df_pace_period（%d 行，无全局依赖）" % len(pace_block.splitlines()))
aimd_block = extract_aimd()
check("struct DfAimdOut" in aimd_block and "df_aimd_pick" in aimd_block,
      "抽到 df_aimd_pick（%d 行）" % len(aimd_block.splitlines()))
check("g_df_" not in aimd_block, "AIMD 纯函数不引用全局状态")

print("== B. 与 sim.py 的 Python 实现逐例一致（防止两套实现漂移） ==")
for i, (args, want) in enumerate(PICK_CASES, 1):
    got = sim.pick_f_cap(*args)
    check(got == want, "pick #%02d sim -> %s（期望 %s）" % (i, got, want))
for i, (args, want) in enumerate(BAND_CASES, 1):
    check(sim.band_pick(*args) == want, "band #%d sim%s -> %d" % (i, args, want))
for i, (args, want) in enumerate(APPLY_CASES, 1):
    check(sim.band_apply(*args) == want, "apply #%d sim%s -> %d" % (i, args, want))
for i, (args, want) in enumerate(AIMD_CASES, 1):
    check(sim.aimd_pick(*args) == want, "aimd #%d sim%s -> %s" % (i, args, want))

if CXX is None:
    print("[skip] 没有 C++ 编译器 - 跳过真代码编译（sim 对照仍已执行）")
    print("\n%d checks, %d failure(s)" % (checks, fails))
    sys.exit(1 if fails else 0)

print("== C. 真代码编译与逐例对照 ==")


def cpp_call(a):
    st, pf, pfr, pv, med, wl, fe, ct, hold, fa, gpu = a
    return ("df_pick_f_cap(%d, %.10g, %s, %.10g, %s, %s, %.10g, %d, %s,"
            " %.10g, %.10g)"
            % (st, pf, "true" if pfr else "false", pv,
               "true" if med else "false", "true" if wl else "false",
               fe, ct, "true" if hold else "false", fa, gpu))


lines = []
for i, (a, _w) in enumerate(PICK_CASES):
    lines.append('    { DfCapPick r = %s; printf("P %%d %%.6f %%d\\n", %d,'
                 ' r.f, r.src); }' % (cpp_call(a), i))
for i, (a, _w) in enumerate(BAND_CASES):
    lines.append('    printf("B %%d %%d\\n", %d, df_band_pick(%d, %.10g, %.10g,'
                 ' %.10g));' % (i, a[0], a[1], a[2], 120.0))
for i, (a, _w) in enumerate(APPLY_CASES):
    lines.append('    printf("A %%d %%u\\n", %d, df_band_apply(%d, %d, %d));'
                 % (i, a[0], a[1], a[2]))

for i, (a, _w) in enumerate(PACE_CASES):
    lines.append('    printf("V %%d %%.6f\\n", %d, df_pace_period(%d, %.10g, %.10g,'
                 ' %.10g, %.10g, %.10g, %s));'
                 % (i, a[0], a[1], a[2], a[3], a[4], a[5],
                    "true" if a[6] else "false"))
for i, (a, _w) in enumerate(AIMD_CASES):
    lines.append('    { DfAimdOut r = df_aimd_pick(%d, %.10g, %.10g, %.10g, %.10g, %d, %s, %s);'
                 ' printf("M %%d %%u %%d\\n", %d, r.k, r.action); }'
                 % (a[0], a[1], a[2], a[3], a[4], a[5],
                    "true" if a[6] else "false", "true" if a[7] else "false", i))

harness = ("#include <cstdio>\n#include <cstdint>\n#include <cmath>\n"
           "typedef unsigned int UINT;\n" + block + "\n" + aimd_block + "\n" + pace_block +
           "\nint main() {\n" + "\n".join(lines) + "\n    return 0;\n}\n")

tmp = tempfile.mkdtemp(prefix="df_cap_")
try:
    cpp = os.path.join(tmp, "cap.cpp")
    exe = os.path.join(tmp, "cap")
    with open(cpp, "w", encoding="utf-8") as f:
        f.write(harness)
    cp = subprocess.run([CXX, "-std=c++17", "-Wall", "-Wextra", "-o", exe, cpp],
                        capture_output=True, text=True)
    check(cp.returncode == 0, "真代码编译通过（%s）" % os.path.basename(CXX))
    if cp.returncode != 0:
        print(cp.stderr[:2000])
        print("\n%d checks, %d failure(s)" % (checks, fails))
        sys.exit(1)

    out = subprocess.run([exe], capture_output=True, text=True).stdout
    got_p, got_b, got_a, got_m, got_v = {}, {}, {}, {}, {}
    for line in out.splitlines():
        t = line.split()
        if t and t[0] == "P":
            got_p[int(t[1])] = (float(t[2]), int(t[3]))
        elif t and t[0] == "B":
            got_b[int(t[1])] = int(t[2])
        elif t and t[0] == "A":
            got_a[int(t[1])] = int(t[2])
        elif t and t[0] == "M":
            got_m[int(t[1])] = (int(t[2]), int(t[3]))
        elif t and t[0] == "V":
            got_v[int(t[1])] = float(t[2])

    for i, (_a, want) in enumerate(PICK_CASES):
        g = got_p.get(i)
        ok = g is not None and abs(g[0] - want[0]) < 1e-6 and g[1] == want[1]
        check(ok, "pick #%02d C++ -> %s（期望 %s）" % (i + 1, g, want))
    for i, (_a, want) in enumerate(BAND_CASES):
        check(got_b.get(i) == want,
              "band #%d C++ -> %s（期望 %d）" % (i + 1, got_b.get(i), want))
    for i, (_a, want) in enumerate(APPLY_CASES):
        check(got_a.get(i) == want,
              "apply #%d C++ -> %s（期望 %d）" % (i + 1, got_a.get(i), want))
    for i, (_a, want) in enumerate(PACE_CASES):
        g = got_v.get(i)
        check(g is not None and abs(g - want) < 0.01,
              "pace #%d C++ -> %s（期望 %.4f）" % (i + 1, g, want))
    for i, (_a, want) in enumerate(AIMD_CASES):
        check(got_m.get(i) == want,
              "aimd #%d C++ -> %s（期望 %s）" % (i + 1, got_m.get(i), want))
finally:
    shutil.rmtree(tmp, ignore_errors=True)

print("\n%d checks, %d failure(s)" % (checks, fails))
sys.exit(1 if fails else 0)
