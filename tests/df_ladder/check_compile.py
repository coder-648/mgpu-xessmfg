#!/usr/bin/env python3
"""把 `160_main.inc` 的约束 ⑤ **原样抽出来编译** 并跑两条时序。

为什么值得：`check.py` 用 Python 复述同一套规则，能验证"逻辑对不对"，但复述本身
可能和 C++ 漂移；这里不复制一行逻辑——直接把源码里的那块 `{ ... }` 嵌进一个桩
（`logf_` / `g_df_mv_hist` / `now_ms` / `c_hz` / `g_df_quality_min` / `g_df_allow_1x`），
用 g++ 编译真代码。语法错、变量拼错、格式串与实参不匹配，都会在这里暴露。

需要 g++/c++；没有就跳过（不算失败）。Linux/WSL 跑，Windows 侧由 cp2077 真机验收。
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
SRC = os.path.join(ROOT, "dynamic_frame", "modules", "160_main.inc")
MARK = "static bool      s_l2_active"

checks = 0
fails = 0


def check(cond, msg):
    global checks, fails
    checks += 1
    if not cond:
        fails += 1
    print("[ %s ] %s" % ("ok" if cond else "FAIL", msg))


CXX = shutil.which("g++") or shutil.which("c++") or shutil.which("clang++")
if CXX is None:
    print("[skip] 没有 g++/c++/clang++ - 跳过真编译检查")
    sys.exit(0)


def strip_span(s, i, j):
    """把 [i, j) 里的注释与字符串替换成空格（保留换行，便于按行定位）。"""
    out = list(s[i:j])
    k = 0
    n = len(out)
    while k < n:
        if k + 1 < n and out[k] == "/" and out[k + 1] == "/":
            while k < n and out[k] != "\n":
                out[k] = " "
                k += 1
            continue
        if k + 1 < n and out[k] == "/" and out[k + 1] == "*":
            while k < n and not (out[k] == "*" and k + 1 < n and out[k + 1] == "/"):
                if out[k] != "\n":
                    out[k] = " "
                k += 1
            for d in range(2):
                if k < n:
                    out[k] = " "
                    k += 1
            continue
        if out[k] in "\"'":
            q = out[k]
            out[k] = " "
            k += 1
            while k < n:
                if out[k] == "\\":
                    out[k] = " "
                    if k + 1 < n and out[k + 1] != "\n":
                        out[k + 1] = " "
                    k += 2
                    continue
                if out[k] == q:
                    out[k] = " "
                    k += 1
                    break
                if out[k] != "\n":
                    out[k] = " "
                k += 1
            continue
        k += 1
    return "".join(out)


src = open(SRC, encoding="utf-8", errors="ignore").read()
pos = src.find(MARK)
check(pos > 0, "源码里找到约束 ⑤ 的状态块（%r）" % MARK)
if pos < 0:
    sys.exit(1)

# 从状态声明往回找包住它的 `{`（那一行只含一个花括号）
open_idx = None
for m in re.finditer(r"^\s*\{\s*$", src[:pos], re.M):
    open_idx = m.start()
check(open_idx is not None, "找到约束 ⑤ 的外层 `{`")
if open_idx is None:
    sys.exit(1)

clean = strip_span(src, open_idx, len(src))
depth = 0
close_idx = None
for ch_i, ch in enumerate(clean):
    if ch == "{":
        depth += 1
    elif ch == "}":
        depth -= 1
        if depth == 0:
            close_idx = open_idx + ch_i
            break
check(close_idx is not None, "花括号成对（找到匹配的 `}`）")
if close_idx is None:
    sys.exit(1)

block = src[open_idx:close_idx + 1]
check("skipped (1x not allowed)" in block and "s_l2_lock_until = now_ms + 3000;" in block,
      "抽出的块就是约束 ⑤（含跳过日志与两处 3 s 锁）")
if fails:
    sys.exit(1)

HARNESS = r"""
#include <cstdio>
#include <cstdlib>
#include <cstdarg>
#include <cstdint>
typedef unsigned long long ULONGLONG;
typedef unsigned int UINT;
static double   g_df_quality_min = 55.0;   /* f_q: 50 fps limiter -> f=40 < 55 */
static bool     g_df_allow_1x = false;
static uint32_t g_df_epoch = 0;            /* v0.1.19：状态块按 epoch 清零 */
static bool     why_quality = false;       /* v0.1.19：换档归因（块内会置位） */
static uint32_t g_df_mv_hist[8] = {0, 0, 0, 0, 0, 0, 0, 0};
static void logf_(const char* fmt, ...) {
    va_list a; va_start(a, fmt); vprintf(fmt, a); va_end(a);
}
int main(int argc, char** argv) {
    g_df_allow_1x = (argc > 1 && argv[1][0] != '0');   /* "1" = allowed, "0" = not */
    UINT   k_new = 3;
    const double c_hz = 120.0;
    /* v0.1.23（R21）：L2 只有在 f_cap 能填满面板时才合法；argv[2] 指定 f_cap。 */
    const double f_cap = (argc > 2) ? atof(argv[2]) : 120.0;
    for (int t = 0; t <= 12000; t += 1000) {
        const ULONGLONG now_ms = static_cast<ULONGLONG>(t);
        k_new = 3;                         /* 速率解：50 fps 输入 -> k=3 */
        const bool fast = (t >= 1000 && t < 9000);
        g_df_mv_hist[0] = fast ? 50u : 100u;
        g_df_mv_hist[7] = fast ? 50u : 0u;
/* ==== 160_main.inc 约束 ⑤（原文，未改动） ==== */
%BLOCK%
/* ==== end ==== */
        printf("@%d %u\n", t, k_new);
    }
    return 0;
}
"""

tmp = tempfile.mkdtemp(prefix="df_ladder_")
try:
    cpp = os.path.join(tmp, "ladder.cpp")
    exe = os.path.join(tmp, "ladder")
    with open(cpp, "w", encoding="utf-8") as f:
        f.write(HARNESS.replace("%BLOCK%", block))
    cp = subprocess.run([CXX, "-std=c++17", "-Wall", "-Wextra", "-o", exe, cpp],
                        capture_output=True, text=True)
    check(cp.returncode == 0, "真代码编译通过（%s）" % os.path.basename(CXX))
    if cp.returncode != 0:
        print(cp.stderr[:2000])

    def run(allow, fcap=120.0):
        args = ["1" if allow else "0", str(fcap)]
        return subprocess.run([exe] + args, capture_output=True, text=True)

    r = run(True, 120.0)
    out = r.stdout
    seq = [int(k) for _, k in re.findall(r"@(\d+) (\d+)", out)]
    check(seq == [3, 3] + [1] * 10 + [3],
          "1x 允许且 f_cap=120：k 序列 %s（L1 -> 1 s 后进 L2 -> 静止 3 s 后退出）" % seq)
    check(out.count("df ladder: L1") == 1, "L1 只报一次")
    check(out.count("df ladder: L2 -") == 1, "L2 只进一次")
    check(out.count("df ladder: L2 exit") == 1, "L2 exit 只报一次")
    check(r.returncode == 0, "1x 允许的运行正常退出")

    # v0.1.23（R21）：f_cap=54 << 120 时 L2 不能进（否则 120 Hz 里 55% 重复帧）
    r = run(True, 54.0)
    out = r.stdout
    seq = [int(k) for _, k in re.findall(r"@(\d+) (\d+)", out)]
    check(seq == [3] * 13, "f_cap=54：k 序列 %s（全程 3，L2 不合法）" % seq)
    check(out.count("L2 blocked (f_cap=") == 1, "L2 blocked 只报一次")
    check("df ladder: L2 -" not in out and "df ladder: L2 exit" not in out,
          "f_cap=54 时没有进入 L2")
    check(r.returncode == 0, "f_cap=54 的运行正常退出")

    r = run(False)
    out = r.stdout
    seq = [int(k) for _, k in re.findall(r"@(\d+) (\d+)", out)]
    check(seq == [3] * 13, "1x 非法：k 序列 %s（全程 3，不会被夹成 2）" % seq)
    check(out.count("skipped (1x not allowed)") == 1, "跳过日志恰好一次")
    check("df ladder: L2 -" not in out, "没有 L2 事件（阶梯整条跳过）")
    check(r.returncode == 0, "1x 非法的运行正常退出")
finally:
    shutil.rmtree(tmp, ignore_errors=True)

print("\n%d checks, %d failure(s)" % (checks, fails))
sys.exit(1 if fails else 0)
