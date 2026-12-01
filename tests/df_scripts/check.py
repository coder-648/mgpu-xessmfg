#!/usr/bin/env python3
"""df_*.bat 的结构静态检查（不需要 Windows，也不启动任何进程）。

为什么需要它：每组真机测试 30–600 秒，一次拼错参数（`--metrics-frame`、
`--run-sec 9000`、标签前缀写错）就是白跑 25 分钟，而且往往到收数据时才
发现。这些错误全部是**纯结构**的，可以在 Linux 上静态查出来。

检查项：
  1. 每个测量脚本恰好一处 `call "%~dp0df__run.bat" "<label>" <fps> "<args>"`；
  2. 标签的数字前缀必须与文件名一致（`df_12_*` → label `12_*`）；
  3. `<args>` 第一个 token 必须是 `--mode`，且带 `--run-sec N`（5..900）；
     带 `--metrics-frames` 的必须 ≤240 s（帧 trace 会很大）；
  4. `<args>` 里每个 `--flag` 都必须真的出现在源码里（`modules/*.inc`、
     `dynamic_frame.cpp`、`include/*.h`）—— 防拼写错误；
  5. 套件脚本（`:step`）引用的组必须有对应 `df_XX_*.bat`，且末尾调用 `df_99`；
  6. 文档里提到的每个 `df_XX` 都要有脚本；README 表格要覆盖每个脚本。

用法：
    tests/df_scripts/run.sh
"""
import glob
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
SCRIPTS = os.path.join(ROOT, "dynamic_frame", "scripts", "cp2077_df_test")
DOCS = [os.path.join(ROOT, "dynamic_frame", "docs", p)
        for p in ("RUN_PLAN_2026-11-28.md", "HANDOFF_2026-11-28.md")]
README = os.path.join(SCRIPTS, "README_DF_TEST.md")

RUN_RE = re.compile(r'call\s+"%~dp0df__run\.bat"\s+"([^"]+)"\s+("?\d+"?|"\?")\s+"([^"]+)"')
STEP_RE = re.compile(r'call\s+:step\s+(\S+)\s+("?\d+"?|\?)\s+"([^"]+)"\s*(?:"([^"]*)")?')
FLAG_RE = re.compile(r"--[a-z0-9][a-z0-9-]*")
PREFIX = re.compile(r"^(\d\d)_")
SKIP = {"df__env.bat", "df__run.bat", "df_kill.bat",
        "df_99_collect.bat", "df_00_preflight.bat",
        # df_98 is the offline verifier (no df__run call, no --run-sec by design).
        "df_98_verify.bat"}

checks = 0
fails = 0


def check(cond, msg):
    global checks, fails
    checks += 1
    if not cond:
        fails += 1
    print("[ %s ] %s" % ("ok" if cond else "FAIL", msg))
    return cond


def known_flags():
    """源码里真实出现过的 --flag（`--flag=v` 取前缀部分）。"""
    srcs = glob.glob(os.path.join(ROOT, "dynamic_frame", "modules", "*.inc"))
    srcs += glob.glob(os.path.join(ROOT, "dynamic_frame", "include", "*.h"))
    srcs.append(os.path.join(ROOT, "dynamic_frame", "dynamic_frame.cpp"))
    flags = set()
    for path in srcs:
        try:
            with open(path, "r", encoding="utf-8", errors="replace") as f:
                flags |= set(FLAG_RE.findall(f.read()))
        except OSError:
            pass
    return flags


def lint_args(where, args, flags, text=""):
    toks = args.split()
    # v0.1.83：VRR + k-pin 基线**没有** `--mode`（那是“固定 Nx”的开关，会把输入锁到
    # 面板/N 并丢掉其余帧）。所以第一段允许 `--mode` 或显式的 VRR/k-pin 声明。
    first_ok = (bool(toks) and toks[0] == "--mode") or ("--df-pace=vrr" in toks) or \
               ("--df-pace=fixed" in toks) or ("--df-k-pin" in toks)
    check(first_ok, "%s: 第一个参数是 --mode 或显式 VRR 基线（实际 %r）"
          % (where, toks[0] if toks else ""))
    unknown = sorted({t.split("=")[0] for t in toks
                      if t.startswith("--") and t.split("=")[0] not in flags})
    check(not unknown, "%s: --flag 都在源码里（未知名: %s）" % (where, unknown or "无"))
    m = re.search(r"--run-sec\s+(\d+)", args)
    if m is None:
        # 无时长限制的脚本必须在头部写明（df_07 就是这样），否则视为漏写。
        check("no --run-sec" in text,
              "%s: 缺 --run-sec 时头部要写明 'no --run-sec'" % where)
        return
    sec = int(m.group(1))
    check(5 <= sec <= 900, "%s: --run-sec %d 在 5..900" % (where, sec))
    if "--metrics-frames" in args:
        check(sec <= 240, "%s: 帧 trace %d s 不超过 240 s" % (where, sec))



def main():
    flags = known_flags()
    check(len(flags) > 100, "从源码提取到 %d 个 --flag" % len(flags))

    files = sorted(glob.glob(os.path.join(SCRIPTS, "df_*.bat")))
    names = [os.path.basename(p) for p in files]
    check(len(files) >= 20, "找到 %d 个 df_*.bat" % len(files))

    # 数字前缀 -> 脚本名（套件引用时要能对上）
    by_prefix = {}
    for n in names:
        m = PREFIX.match(n.replace("df_", "", 1))
        if m:
            by_prefix.setdefault(m.group(1), []).append(n)

    labels = []
    for path, name in zip(files, names):
        if name in SKIP:
            continue
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            text = f.read()
        # .bat 必须纯 ASCII：cmd 按 OEM codepage（本机 cp936）读文件，UTF-8 中文注释
        # 会被拼成非法字节序列，把 rem 行当成命令执行（2026-11-28 实测：
        # 'RSS' 不是内部或外部命令）。说明放 README（markdown，不执行）。
        non_ascii = [ln for ln, line in enumerate(text.splitlines(), 1)
                     if any(ord(ch) > 126 for ch in line)]
        check(not non_ascii, "%s: 纯 ASCII（非 ASCII 行: %s）"
              % (name, non_ascii[:5] or "无"))
        steps = STEP_RE.findall(text)
        if steps:
            print("\n--- 套件 %s（%d 组）---" % (name, len(steps)))
            check(len(steps) >= 2, "%s: 至少两组" % name)
            seen = set()
            for label, fps, args, _note in steps:
                check(label not in seen, "%s: 套件内标签 %r 不重复" % (name, label))
                seen.add(label)
                pre = PREFIX.match(label)
                if check(pre is not None, "%s: 组标签 %r 有两位数字前缀" % (name, label)):
                    check(pre.group(1) in by_prefix,
                          "%s: 组 %s 有对应脚本 %s"
                          % (name, label, by_prefix.get(pre.group(1), "（缺失）")))
                lint_args("%s/%s" % (name, label), args, flags, text)
                fps_n = fps.strip('"')
                check(fps_n == "?" or 20 <= int(fps_n) <= 120,
                      "%s: 限帧 %s 合法" % (name, fps))
            check("df_99_collect.bat" in text, "%s: 末尾调用 df_99_collect" % name)
            continue

        print("\n--- %s ---" % name)
        calls = RUN_RE.findall(text)
        if not check(len(calls) == 1, "%s: 恰好一处 df__run 调用（实际 %d）"
                     % (name, len(calls))):
            continue
        label, fps, args = calls[0]
        fpre = PREFIX.match(name.replace("df_", "", 1))
        lpre = PREFIX.match(label)
        check(bool(fpre and lpre and fpre.group(1) == lpre.group(1)),
              "%s: 标签 %r 的数字前缀与文件名一致" % (name, label))
        fps_n = fps.strip('"')
        check(fps_n == "?" or 20 <= int(fps_n) <= 120, "%s: 限帧 %s 合法" % (name, fps))
        lint_args(name, args, flags, text)

    print("\n--- 文档 ↔ 脚本 ---")
    doc_refs = set()
    for doc in DOCS:
        try:
            with open(doc, "r", encoding="utf-8", errors="replace") as f:
                doc_refs |= set(re.findall(r"df_(\d\d)_", f.read()))
        except OSError:
            check(False, "读不到 %s" % doc)
    missing = sorted(doc_refs - set(by_prefix) - {"99"})
    check(not missing, "文档提到的 df_XX 都有脚本（缺: %s）" % (missing or "无"))

    with open(README, "r", encoding="utf-8", errors="replace") as f:
        readme = f.read()
    undocumented = [n for n in names
                    if n not in ("df__env.bat", "df__run.bat", "df_kill.bat")
                    and n not in readme]
    check(not undocumented, "README_DF_TEST 覆盖每个脚本（缺: %s）"
          % (undocumented or "无"))

    print("\n%d checks, %d failure(s)" % (checks, fails))
    return 0 if fails == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
