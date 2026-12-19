#!/usr/bin/env python3
"""v0.1.160：档位规则的唯一实现（真编译 + Python 复述 + 真机锚点）。

0.1.160 把决策收敛成**一个**式子（040 的 `df_k_from_w`）：

    k = clamp( ceil(out_min · C · w / 1000), kmin, kmax )

其中 w = 渲染卡每输入帧占用 GPU 的时长（ms，MEASURE 态无节流下实测）。
1/w 是这一档每输入帧的可持续速率，k/w 是输出率；要求 ≥ out_min·C。

历史上这里校验过 df_k_feasible / df_k_from_c / df_k_mode / out_min_dn —— 它们
都是"用当前档的 w 判断别的档"或"滞回"的产物，已随 0.1.160 一并删除。本文件
只校验仍然存在的两个纯函数：

    df_k_budget_ms(k, vb, out_min) = k*vb/out_min    这一档每输入帧的预算（打印用）
    df_k_from_w(w, C, out_min, kmin, kmax)            唯一决策式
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


def extract():
    src = open(SRC, encoding="utf-8", errors="ignore").read()
    out = []
    for sym, tail in (("static inline double df_k_budget_ms", "}"),
                      ("static inline UINT df_k_from_w", "}")):
        start = src.index(sym)
        i = src.index("{", start)
        depth = 0
        for j in range(i, len(src)):
            if src[j] == "{":
                depth += 1
            elif src[j] == "}":
                depth -= 1
                if depth == 0:
                    out.append(src[start:j + 1])
                    break
    return "\n\n".join(out)


# ---------------- Python 复述 ----------------
def py_budget(k, vb, out_min):
    if k < 1 or vb <= 0:
        return 0.0
    b = k * vb
    if out_min > 0.01:
        b /= out_min
    return b


def py_from_w(w, c, out_min, kmin=2, kmax=4):
    kmin = max(2, kmin)
    kmax = max(kmin, kmax)
    if not (w > 0) or not (c > 1.0) or not (out_min > 0.01):
        return kmin
    import math
    k = math.ceil(out_min * c * w / 1000.0)
    if k < 0:
        return kmin
    return max(kmin, min(kmax, int(k)))


# ---------------- 真机锚点（97_vrrfill 实测 w） ----------------
VB120 = 1000.0 / 120.0
CASES = [
    # (w_ms, C, out_min, kmin, kmax, 期望k, 说明)
    (13.7, 120.0, 0.85, 2, 4, 2, "Quality 轻载（88fps 原生附近）"),
    (11.5, 120.0, 0.85, 2, 4, 2, "启动 DLAA 第一次决策"),
    (16.9, 120.0, 0.85, 2, 4, 2, "Quality 稳态（k=2 输出 ~120）"),
    (17.9, 120.0, 0.85, 2, 4, 2, "Quality 偏重（仍 x2）"),
    (19.5, 120.0, 0.85, 2, 4, 2, "刚好在 x2 预算内（19.6）"),
    (19.7, 120.0, 0.85, 2, 4, 3, "越过 x2 预算 -> x3"),
    (25.0, 120.0, 0.85, 2, 4, 3, "DLAA k=3（40fps）"),
    (29.3, 120.0, 0.85, 2, 4, 3, "刚好在 x3 预算内（29.4）"),
    (33.0, 120.0, 0.85, 2, 4, 4, "30fps 场景 -> x4"),
    (43.4, 120.0, 0.85, 2, 4, 4, "极限：公式给 5，夹到 kmax=4"),
    (33.0, 120.0, 1.00, 2, 4, 4, "贴满模式同一场景"),
    (25.0, 120.0, 1.00, 2, 4, 3, "贴满模式 DLAA"),
    (16.0, 120.0, 1.00, 2, 4, 2, "贴满模式轻载"),
    (25.0, 60.0, 0.85, 2, 4, 2, "60Hz 面板、同为 25ms -> x2"),
    (33.0, 60.0, 0.85, 2, 4, 2, "60Hz 面板 33ms -> x2"),
    (41.0, 60.0, 0.85, 2, 4, 3, "60Hz 面板 41ms -> x3"),
    (0.0, 120.0, 0.85, 2, 4, 2, "无样本 -> kmin"),
    (10.0, 120.0, 0.85, 2, 4, 2, "极轻（数学上 k=1）-> 夹到 2"),
]
CXX = shutil.which("g++") or shutil.which("c++") or shutil.which("clang++")

print("== A. 抽取纯函数 ==")
block = extract()
check("df_k_budget_ms" in block and "df_k_from_w" in block,
      "抽到 df_k_budget_ms + df_k_from_w")
check("g_df_" not in block, "两个函数都不依赖全局（可离线验）")

print("== B. 真机锚点（Python 复述） ==")
for (w, c, om, kmin, kmax, want, why) in CASES:
    got = py_from_w(w, c, om, kmin, kmax)
    check(got == want, "w=%5.1f C=%3.0f out_min=%.2f -> k=%d（期望 %d）%s"
          % (w, c, om, got, want, why))

print("== C. 每档预算（打印口径） ==")
check(abs(py_budget(2, VB120, 0.85) - 19.607) < 0.01, "k=2 预算 = 2*vb/0.85 ~ 19.61 ms")
check(abs(py_budget(3, VB120, 0.85) - 29.412) < 0.02, "k=3 预算 ~ 29.41 ms")
check(abs(py_budget(4, VB120, 0.85) - 39.216) < 0.02, "k=4 预算 ~ 39.22 ms")
check(py_budget(0, VB120, 0.85) == 0.0, "k=0 -> 0")

if CXX is None:
    print("[skip] 没有 C++ 编译器")
    print("%d checks, %d failure(s)" % (checks, fails))
    sys.exit(1 if fails else 0)

print("== D. 真编译：C++ 与 Python 逐例一致 ==")
tmp = tempfile.mkdtemp(prefix="dfgear_")
L = ["#include <cmath>", "#include <cstdio>", "typedef unsigned int UINT;", block,
     "int main(void) {"]
for i, (w, c, om, kmin, kmax, want, why) in enumerate(CASES):
    L.append('    printf("K %d %u", ' + str(i) + ', df_k_from_w('
             + repr(float(w)) + ', ' + repr(float(c)) + ', ' + repr(float(om))
             + ', ' + str(kmin) + 'u, ' + str(kmax) + 'u)); putchar(10);')
L.append('    printf("B %d %f", 2, df_k_budget_ms(2u, ' + repr(VB120) + ', 0.85)); putchar(10);')
L.append('    printf("B %d %f", 3, df_k_budget_ms(3u, ' + repr(VB120) + ', 0.85)); putchar(10);')
L.append("    return 0;")
L.append("}")
cpp = os.path.join(tmp, "g.cpp")
open(cpp, "w").write(chr(10).join(L))
exe = os.path.join(tmp, "g")
r = subprocess.run([CXX, "-O0", "-std=c++17", "-o", exe, cpp],
                   capture_output=True, text=True)
check(r.returncode == 0, "编译 df_k_from_w / df_k_budget_ms")
if r.returncode != 0:
    print(r.stderr[:2000])
else:
    out = subprocess.run([exe], capture_output=True, text=True).stdout
    kk, bud = {}, {}
    for line in out.splitlines():
        q = line.split()
        if len(q) == 3 and q[0] == "K":
            kk[int(q[1])] = int(q[2])
        elif len(q) == 3 and q[0] == "B":
            bud[int(q[1])] = float(q[2])
    for i, (w, c, om, kmin, kmax, want, why) in enumerate(CASES):
        check(kk.get(i) == want,
              "C++ w=%5.1f C=%3.0f -> k=%s（期望 %d）" % (w, c, kk.get(i), want))
    check(abs(bud.get(2, 0.0) - py_budget(2, VB120, 0.85)) < 0.01,
          "C++ k=2 预算与 Python 一致（%.3f）" % bud.get(2, 0.0))
    check(abs(bud.get(3, 0.0) - py_budget(3, VB120, 0.85)) < 0.01,
          "C++ k=3 预算与 Python 一致（%.3f）" % bud.get(3, 0.0))

shutil.rmtree(tmp, ignore_errors=True)
print("%d checks, %d failure(s)" % (checks, fails))
sys.exit(1 if fails else 0)
