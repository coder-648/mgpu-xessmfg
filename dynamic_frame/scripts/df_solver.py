#!/usr/bin/env python3
"""清装决策层的**纯函数求解器** + 历史目录回放。

来源：`dynamic_frame/docs/DESIGN_CLEAN_SLATE_2026-11-28.md`
  §2.1 约束 ①②③④⑤⑥、§2.2 字典序目标、§2.5.1 平滑充要条件、§2.8 节拍。

只做两件事，都是纯计算，没有 OS 依赖：

  solve()    给 (c_in, f_cpu, c_out, refresh) 返回一个 Decision
  replay()   从 metrics/<stamp>/ 回放"按新模型这组会选哪个 k"

核心结论（§2.5.1）写死在这里：面板固定刷新时，**平滑 ⇔ 每个 vblank 一个新帧**，
即内容速率 C 必须等于 refresh；于是 f_render = refresh/k，而 k 只是三选一：

    k = refresh / f*,   f* = max{ f ∈ {refresh/2, refresh/3, refresh/4} : f ≤ f_cap }

`f_cap = min(1/c_in, f_cpu)`：前者是渲染卡的 GPU 容量（R6/R7 直接给），后者是
游戏自己（CPU/引擎/限帧）能到多少，只有 probe 或游戏内限帧知道。

用法：
    python3 df_solver.py solve --c-in 9.0 --f-cpu 58
    python3 df_solver.py solve --c-in 9.0 --f-cpu 58 --tie max_margin --json
    python3 df_solver.py replay <metrics 目录 ...> [--log <consumer log> ...]
"""

import argparse
import glob
import json
import math
import os
import re
import statistics as st

# --------------------------------------------------------------------------- #
# 模型参数（全部是物理量；经验值只留 tie_break，因为它是产品取舍，不是模型）
# --------------------------------------------------------------------------- #
K_MIN = 2          # libxess_fg 1.3.1 的下限：SetNumInterpolatedFrames(0) 被拒
K_MAX = 4          # 画质上限（§2.1 ⑥）；--df-quality-cap 可以更低
L_MAX = 1.0        # 利用率上限；1.0 = 用 c_in 的分位点直接当上界（§2.5 结论 2）


def k_grid(refresh_hz, k_min=K_MIN, k_max=K_MAX, allow_1x=False):
    """平滑输出下可选的 k。C 恒等于 refresh，所以格点只有 k（m=1，§2.3 的 T_tick=k）。

    allow_1x：把 k=1（**关掉帧生成**）也放进格点。只在 f_cap ≥ R 时才有意义 ——
    那说明游戏自己就能跑满面板，插帧只会把 130 fps 压到 60 再插 60 张假帧。
    依据：AMD 的 FI swapchain 文档 "If the application could run significantly faster
    than half the monitor refresh rate, FSR FG will slow down the application to half
    refresh rate … disabling can result in less input latency"；OptiScaler 的动态 count
    也允许 minCount = 0 → 1X。
    """
    lo = 1 if allow_1x else max(2, k_min)
    return [k for k in range(lo, k_max + 1)]


class Decision(object):
    """一次决策的全部产出。字段名尽量与 windows.jsonl / 文档一致，方便对照。"""

    def __init__(self, **kw):
        self.refresh_hz = kw.get("refresh_hz", 0.0)
        self.c_hz = kw.get("c_hz", 0.0)              # 内容速率（= 输出帧率）
        self.k = kw.get("k", 0)
        self.f_render = kw.get("f_render", 0.0)      # C/k，credit 会把输入钉到这里
        self.l_r = kw.get("l_r", 0.0)                # 渲染卡占用
        self.l_c = kw.get("l_c", 0.0)                # 消费卡占用
        self.smooth = kw.get("smooth", False)        # C == refresh 且每 vblank 一个新帧
        self.feasible = kw.get("feasible", False)
        self.beat_hz = kw.get("beat_hz", 0.0)        # |C/k - f_cpu|（§2.8）
        self.repeats_hz = kw.get("repeats_hz", 0.0)  # C < refresh 时每秒多少个 vblank 没有新帧
        self.reason = kw.get("reason", "")
        self.rows = kw.get("rows", [])               # 每个 k 的可行性（explain）
        self.fg_off = kw.get("fg_off", False)   # k=1：关掉帧生成，直接 1x 输出
        self.f_cap_hz = kw.get("f_cap_hz", 0.0)
        self.f_cpu_hz = kw.get("f_cpu_hz", None)

    def as_dict(self):
        d = dict(self.__dict__)
        d.pop("rows")
        return d

    def __str__(self):
        head = "C=%.0f Hz  k=%d  f=%.2f fps  L_r=%.3f" % (self.c_hz, self.k, self.f_render, self.l_r)
        if self.l_c:
            head += "  L_c=%.3f" % self.l_c
        if not self.smooth:
            head += "  NOT SMOOTH"
        out = [head, "  " + self.reason]
        for r in self.rows:
            out.append("   k=%d: %s" % (r["k"], r["why"]))
        return "\n".join(out)


def solve(c_in_ms, f_cpu_hz=None, c_out_ms=0.0, refresh_hz=120.0,
          k_min=K_MIN, k_max=K_MAX, tie_break="min_k", l_max=L_MAX,
          mode="pin", beat_max_hz=None, vrr=False, allow_1x=False):
    """按 §2.1 的约束在 k 格点上求解。

    c_in_ms     渲染卡每输入帧的 GPU 成本（R6_c_in_p95_ms；调用方决定用 p50 还是 p95）
    f_cpu_hz    游戏自己能到多少帧（probe 的自由速率 / 游戏内限帧）；None = 未知
    c_out_ms    消费卡每**输出帧**的成本（P_work_ms / k）；0 = 不构成约束
    refresh_hz  面板刷新率（固定）；`vrr=True` 时它只是**上限**，不再是格点
    tie_break   "min_k"（§2.2/§2.5.1：内容率最高、插帧质量最好）或
                "max_margin"（§2.5 的验算口径：渲染卡余量最大）
    mode        "pin"：credit 把输入钉到 C/k ⇒ beat 恒为 0（当前实现）
                "free"：不节流，要求 |k·f_cpu − C| ≤ beat_max_hz（§2.8.1 ⑦）
    allow_1x    True = 允许 k=1（关掉帧生成）。只在 f_cap >= refresh 时有意义。
    vrr         True = 显示器跟随输出（G-Sync/FreeSync）：C 不必等于面板刷新，
                于是"平滑"只剩下"间距恒定"这一个条件，最优解退化成 k 最小。
                （DESIGN_OBJECTIVE §4.3：这是单卡 FG 收益的一半来源）
    """
    R = float(refresh_hz)
    if R <= 0:
        raise ValueError("refresh_hz must be > 0")
    rows = []
    feasible = []

    # ---- VRR：面板跟随 C，"满帧"这条约束消失 -------------------------------
    if vrr and f_cpu_hz is not None:
        f = float(f_cpu_hz)
        for k in k_grid(R, k_min, k_max, allow_1x):
            c = k * f
            l_r = c_in_ms * f / 1000.0
            l_c = c_out_ms * c / 1000.0 if c_out_ms else 0.0
            why = []
            ok = True
            if c > R * 1.0001:
                ok = False
                why.append("C %.1f > panel %.0f" % (c, R))
            if l_r > l_max + 1e-9:
                ok = False
                why.append("L_r %.3f > %.2f" % (l_r, l_max))
            if l_c > l_max + 1e-9:
                ok = False
                why.append("L_c %.3f > %.2f" % (l_c, l_max))
            if ok:
                why.append("ok")
            rows.append({"k": k, "f": f, "l_r": l_r, "l_c": l_c,
                         "ok": ok, "why": "; ".join(why)})
            if ok:
                feasible.append(rows[-1])
        if feasible:
            pick = min(feasible, key=lambda r: r["k"])   # 最小倍率 = 最多原始帧
            return Decision(refresh_hz=R, c_hz=pick["k"] * f, k=pick["k"], f_render=f,
                            l_r=pick["l_r"], l_c=pick["l_c"], smooth=True, feasible=True,
                            beat_hz=0.0, repeats_hz=0.0, f_cap_hz=f,
                            f_cpu_hz=f_cpu_hz, rows=rows,
                            reason="VRR：面板跟随 %.1f Hz，k=%d 且不节流（f=%.2f 原样保留）"
                                   % (pick["k"] * f, pick["k"], f))
        return Decision(refresh_hz=R, c_hz=k_max * f, k=k_max, f_render=f,
                        l_r=c_in_ms * f / 1000.0,
                        l_c=(c_out_ms * k_max * f / 1000.0) if c_out_ms else 0.0,
                        smooth=False, feasible=False, beat_hz=0.0,
                        repeats_hz=max(0.0, k_max * f - R),
                        f_cap_hz=f, f_cpu_hz=f_cpu_hz, rows=rows,
                        reason="VRR 也救不了：k=%d × %.2f = %.1f Hz > 面板 %.0f Hz，"
                               "只能节流到 %.2f fps 或接受撕裂"
                               % (k_max, f, k_max * f, R, R / k_max))

    for k in k_grid(R, k_min, k_max, allow_1x):
        f = R / float(k)
        l_r = c_in_ms * f / 1000.0
        l_c = c_out_ms * R / 1000.0 if c_out_ms else 0.0
        why = []
        ok = True
        # ④ 供给：pin 模式下要把输入钉到 f，游戏必须至少能到 f
        if f_cpu_hz is not None and mode == "pin" and f > f_cpu_hz * 1.0001:
            ok = False
            why.append("supply %.1f > f_cpu %.1f" % (f, f_cpu_hz))
        # ⑦ 节拍：free 模式允许的速率差
        if f_cpu_hz is not None and mode == "free" and beat_max_hz is not None:
            beat = abs(k * f_cpu_hz - R)
            if beat > beat_max_hz:
                ok = False
                why.append("beat %.1f > %.1f" % (beat, beat_max_hz))
        # ② 渲染卡
        if l_r > l_max + 1e-9:
            ok = False
            why.append("L_r %.3f > %.2f" % (l_r, l_max))
        # ③ 消费卡
        if l_c > l_max + 1e-9:
            ok = False
            why.append("L_c %.3f > %.2f" % (l_c, l_max))
        if ok:
            why.append("ok")
        rows.append({"k": k, "f": f, "l_r": l_r, "l_c": l_c,
                     "ok": ok, "why": "; ".join(why)})
        if ok:
            feasible.append(rows[-1])

    f_cap = None
    if f_cpu_hz is not None:
        f_cap = min(1000.0 / c_in_ms if c_in_ms > 0 else float("inf"), f_cpu_hz)
    elif c_in_ms > 0:
        f_cap = 1000.0 / c_in_ms

    if feasible:
        if tie_break == "max_margin":
            pick = min(feasible, key=lambda r: (r["l_r"], -r["k"]))
        else:
            pick = min(feasible, key=lambda r: r["k"])
        k = pick["k"]
        fg_off = (k == 1)
        # pin：credit 把输入钉到 C/k，节拍归零；free：输入按 f_cpu 自由跑，节拍 = 速率差
        f_run = (R / float(k)) if mode == "pin" else float(f_cpu_hz)
        beat = abs(k * f_run - R) if f_cpu_hz is not None else 0.0
        l_r = c_in_ms * f_run / 1000.0
        # free 模式下 C 没到 R 时，缺口按 vblank 数算（每秒多少个 vblank 没有新帧）；
        # 超供（k·f > R）时不是"重复"而是"丢帧"，所以只在缺口方向填 repeats。
        repeats = max(0.0, R - k * f_run) if mode == "free" else 0.0
        if mode == "free" and repeats > 0.0:
            reason = ("k=%d × f=%.2f = %.1f Hz < %.0f：不节流，但每秒 %.1f 个 vblank 没有新帧"
                      "（beat %.1f Hz）" % (k, f_run, k * f_run, R, repeats, beat))
        elif mode == "free":
            reason = "k=%d × f=%.2f = %.1f Hz，正好落在 %.0f Hz 上（beat %.2f Hz）" % (
                k, f_run, k * f_run, R, beat)
        else:
            reason = "C=%.0f 每个 vblank 一个新帧（k=%d，输入 %.2f fps，节流到 C/k）" % (
                R, k, f_run)
        return Decision(refresh_hz=R, c_hz=R, k=k, f_render=f_run, l_r=l_r, fg_off=fg_off,
                        l_c=pick["l_c"], smooth=True, feasible=True,
                        beat_hz=beat, repeats_hz=repeats, f_cap_hz=f_cap or 0.0,
                        f_cpu_hz=f_cpu_hz, rows=rows, reason=reason)

    # ---- free 模式无解：输入跑自己的速率，节拍就是那个差（§2.8.1 ⑦） ----
    if mode == "free" and f_cpu_hz is not None:
        best = min(k_grid(R, k_min, k_max, allow_1x), key=lambda kk: abs(kk * f_cpu_hz - R))
        beat = abs(best * f_cpu_hz - R)
        return Decision(refresh_hz=R, c_hz=R, k=best, f_render=f_cpu_hz,
                        l_r=(c_in_ms * f_cpu_hz / 1000.0) if c_in_ms > 0 else 0.0,
                        l_c=(c_out_ms * R / 1000.0) if c_out_ms else 0.0,
                        smooth=False, feasible=False, beat_hz=beat, repeats_hz=beat,
                        f_cap_hz=f_cap or 0.0, f_cpu_hz=f_cpu_hz, rows=rows,
                        reason="free 模式下最接近的是 k=%d × %.2f = %.1f Hz，与 %.0f 差 %.1f Hz"
                               "（超过 beat 上限）——要么节流到 %.1f fps，要么接受这个节拍"
                               % (best, f_cpu_hz, best * f_cpu_hz, R, beat, R / float(best)))

    # ---- 不可行：诚实报出上限，不要假装均匀（§2.5.1 末行、§2.5 例 3） ----
    # 能达到的内容速率上限：k_max 张/批 × 每批能来的最大速率
    caps = []
    if f_cpu_hz is not None:
        caps.append(f_cpu_hz)
    if c_in_ms > 0:
        caps.append(l_max * 1000.0 / c_in_ms)
    f_eff = min(caps) if caps else 0.0
    c_max = k_max * f_eff
    if c_max > R:
        c_max = R
    repeats = max(0.0, R - c_max)
    # 说清是谁卡住的（优先级：消费卡 > 渲染卡 > 供给）
    l_c = c_out_ms * R / 1000.0 if c_out_ms else 0.0
    l_r = c_in_ms * f_eff / 1000.0 if c_in_ms > 0 else 0.0
    budget_ms = k_max * 1000.0 / R          # k_max 时每个输入帧允许的 GPU 成本
    blocked = []
    if l_c > l_max + 1e-9:
        blocked.append("c_out %.2f ms/output > %.2f ms per vblank" % (c_out_ms, 1000.0 / R))
    if c_in_ms > 0 and c_in_ms > budget_ms:
        blocked.append("c_in %.2f ms > %.2f ms per input frame at k=%d" % (c_in_ms, budget_ms, k_max))
    if f_cpu_hz is not None and f_cpu_hz * k_max < R:
        blocked.append("k=%d x f_cpu %.1f = %.1f Hz < %.0f" % (k_max, f_cpu_hz, f_cpu_hz * k_max, R))
    return Decision(refresh_hz=R, c_hz=c_max, k=k_max, f_render=f_eff, l_r=l_r,
                    l_c=l_c, smooth=False, feasible=False,
                    beat_hz=0.0, repeats_hz=repeats, f_cap_hz=f_cap or 0.0,
                    f_cpu_hz=f_cpu_hz, rows=rows,
                    reason="在 %.0f Hz 面板上做不到平滑：内容速率上限 %.1f Hz，"
                           "每秒 %.1f 个 vblank 没有新帧%s"
                           % (R, c_max, repeats,
                              ("（" + "；".join(blocked) + "）") if blocked else ""))


def legacy_k(c_in_ms, f_cpu_hz, refresh_hz=120.0, k_min=K_MIN, k_max=K_MAX):
    """第五轮之前的决策（`df_control_tick` 的旧逻辑），只保留**稳态**部分给等价性测试用。

    旧规则：k = ceil(R / f_cpu)，夹到 [k_min, k_max]；A11 与探针门的修正见
    DESIGN_CHAIN_AUDIT §7.4。/ 没有渲染卡容量约束（那是第 2 步才接上的）。

    存在的意义：证明"换成闭式"在稳态上**不改变行为** —— 变的只是收敛速度与
    （f_cpu 未知时的）保守程度。
    """
    R = float(refresh_hz)
    if f_cpu_hz is None or f_cpu_hz <= 1.0:
        return None
    k = int(math.ceil(R / float(f_cpu_hz)))
    return max(k_min, min(k_max, k))


# --------------------------------------------------------------------------- #
# 回放：把历史目录喂给上面的纯函数
# --------------------------------------------------------------------------- #
RUN_RE = re.compile(r"--df-quality-cap\s+(\d+)")
PROBE_RE = re.compile(r"probe: window closed, free=([0-9.]+) fps")
LOG_STAMP_RE = re.compile(r"_(\d{8})_(\d{6})\.log$")


def match_logs(dir_path, logs_dir, window_s=30):
    """按时间戳把 metrics/<stamp>/ 配到同一次运行的 consumer 日志。

    metrics 目录名是 `YYYYMMDD-HHMMSS`（进程起来时打的），日志是
    `<label>_YYYYMMDD_HHMMSS.log`（同一时刻，差几秒）。相差超过 window_s 的
    不配，宁可少给数据也不配错。
    """
    stamp = os.path.basename(os.path.normpath(dir_path))
    m = re.match(r"(\d{8})-(\d{6})$", stamp)
    if not m:
        return []
    want = m.group(1) + m.group(2)
    best, best_dt = None, window_s + 1
    for p in glob.glob(os.path.join(logs_dir, "*.log")):
        lm = LOG_STAMP_RE.search(os.path.basename(p))
        if not lm:
            continue
        dt = abs(_secs(lm.group(1) + lm.group(2)) - _secs(want))
        if dt < best_dt:
            best, best_dt = p, dt
    return [best] if best else []


def _secs(stamp14):
    """YYYYMMDDHHMMSS -> 秒（只在同一天比较，够用）。"""
    try:
        d, t = stamp14[:8], stamp14[8:]
        return (int(d[6:8]) * 86400 + int(t[0:2]) * 3600 + int(t[2:4]) * 60 + int(t[4:6]))
    except ValueError:
        return 0


def load_windows(path):
    if os.path.isdir(path):
        path = os.path.join(path, "windows.jsonl")
    rows = []
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            try:
                rows.append(json.loads(line))
            except ValueError:
                pass
    return rows


def load_run(path):
    d = path if os.path.isdir(path) else os.path.dirname(path)
    p = os.path.join(d, "run.json")
    try:
        with open(p, "r", encoding="utf-8", errors="replace") as f:
            return json.load(f)
    except (OSError, ValueError):
        return {}


def probe_rates_from_log(path):
    out = []
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            for line in f:
                m = PROBE_RE.search(line)
                if m:
                    out.append(float(m.group(1)))
    except OSError:
        pass
    return out


def replay(path, probe_free_hz=None, tie_break="min_k", l_max=L_MAX, refresh=None,
           k_max=None, log_paths=(), f_cpu_from="auto"):
    """返回一组的分析结果（dict）。任何缺失的量都用 None 标出来，不猜。"""
    rows = load_windows(path)
    run = load_run(path)
    res = {"dir": os.path.basename(os.path.normpath(path)) if os.path.isdir(path)
                  else os.path.basename(os.path.dirname(path)),
           "path": path, "n_windows": len(rows)}
    if not rows:
        res["error"] = "no windows"
        return res

    # 稳态：取出现最多的 k，剔除换档窗与空窗
    counts = {}
    for r in rows:
        if not r.get("M1_batches"):
            continue
        k = int(r.get("k") or 0)
        if k >= 2:
            counts[k] = counts.get(k, 0) + 1
    if not counts:
        res["error"] = "no batch windows"
        return res
    k_actual = max(counts, key=lambda x: counts[x])
    steady = [r for r in rows if int(r.get("k") or 0) == k_actual and r.get("M1_batches")]

    R = refresh
    if R is None:
        R = (run.get("env") or {}).get("refresh_hz") or 120.0
    res["refresh_hz"] = R
    res["k_actual"] = k_actual
    res["k_windows"] = " ".join("%d:%d" % (k, counts[k]) for k in sorted(counts))

    # 1a（2026-11-28）：决策用的 c_in 换成 p95 口径（R6_c_in_p95_ms）。
    # p25 版本保留作对照：p95/p25 的比值就是"最坏 5%"相对中位侧的放大倍数，
    # 它决定 L_max=1.0 是否站得住（约定 ≤ 1.15）。
    cin25 = [r["R6_c_in_ms"] for r in steady if r.get("R6_c_in_ms")]
    cin95 = [r["R6_c_in_p95_ms"] for r in steady if r.get("R6_c_in_p95_ms")]
    res["c_in_p25_ms"] = st.median(cin25) if cin25 else None
    res["c_in_p95_ms"] = st.median(cin95) if cin95 else None
    if res["c_in_p95_ms"] is not None:
        res["c_in_ms"] = res["c_in_p95_ms"]
        res["c_in_src"] = "p95"
    else:
        res["c_in_ms"] = res["c_in_p25_ms"]
        res["c_in_src"] = "p25 (no R6_c_in_p95_ms - older build)"
    if res["c_in_p25_ms"] and res["c_in_p95_ms"]:
        res["p95_over_p25"] = res["c_in_p95_ms"] / res["c_in_p25_ms"]
    else:
        res["p95_over_p25"] = None
    # c_out（消费卡每个输出的成本）：只能用**我们自己的 CPU 工作** P_work_ms/k。
    # 不能用 P_total_ms/k —— 那个数含 Present 内的 XeFG 节拍等待和 credit 等待，
    # 2026-11-28 06:06 实测同一组里 P_total/k = 8.69 ms 而 P_work/k = 0.19 ms（差 45×），
    # 用前者会把 L_c 误报成 1.04（"120 Hz 不可达"），实际只有 0.023。
    work = [r["P_work_ms"] / float(k_actual) for r in steady if r.get("P_work_ms")]
    tot = [r["P_total_ms"] / float(k_actual) for r in steady if r.get("P_total_ms")]
    res["c_out_total_ms"] = st.median(tot) if tot else None
    if work and st.median(work) > 0.0:
        res["c_out_ms"] = st.median(work)
        res["c_out_src"] = "P_work/k (our CPU work)"
    elif tot:
        res["c_out_ms"] = st.median(tot)
        res["c_out_src"] = "P_total/k (upper bound, includes waits)"
    else:
        res["c_out_ms"] = None
        res["c_out_src"] = None

    # f_cpu：优先显式覆盖，其次 K_probe_free_hz，其次日志，最后（可选）观测输入率
    f_cpu = probe_free_hz
    if f_cpu is None:
        pf = [r["K_probe_free_hz"] for r in rows if r.get("K_probe_free_hz")]
        pf = [v for v in pf if v and v > 1.0]
        if pf:
            f_cpu = st.median(pf)
            res["f_cpu_src"] = "K_probe_free_hz(%d)" % len(pf)
    if f_cpu is None and log_paths:
        vals = []
        for lp in log_paths:
            vals += probe_rates_from_log(lp)
        if vals:
            f_cpu = st.median(vals)
            res["f_cpu_src"] = "log(%d probe windows)" % len(vals)
    if f_cpu is None and f_cpu_from == "observed":
        ig = [r["I_game_ms"] for r in steady if r.get("I_game_ms")]
        if ig:
            f_cpu = 1000.0 / st.median(ig)
            res["f_cpu_src"] = "observed input rate (lower bound)"
    res["f_cpu_hz"] = f_cpu
    if f_cpu is None:
        res["f_cpu_src"] = "unknown (no probe, no limiter override)"

    kmax = k_max
    if kmax is None:
        cfg = run.get("config") or {}
        kmax = cfg.get("k_max") if 2 <= (cfg.get("k_max") or 0) <= 4 else K_MAX
    res["k_max"] = kmax

    if res["c_in_ms"] is None:
        res["error"] = "no R6_c_in_ms (run predates the R group)"
        return res

    # 实际占用：用实测 k 与实测 f 校核一遍（不信 c_in 的绝对值也能看一致性）
    ig = [r["I_game_ms"] for r in steady if r.get("I_game_ms")]
    res["f_actual"] = (1000.0 / st.median(ig)) if ig else None

    sol = solve(res["c_in_ms"], f_cpu, res["c_out_ms"] or 0.0, R,
                k_max=kmax, tie_break=tie_break, l_max=l_max)
    res["solver"] = sol.as_dict()
    res["solver_rows"] = sol.rows
    res["verdict"] = ("same" if sol.k == k_actual and sol.smooth else
                      ("differs" if sol.smooth else "no smooth answer"))
    return res


def _fmt(v, spec="%.2f", none="-"):
    return none if v is None else spec % v


def cmd_solve(a):
    d = solve(a.c_in, a.f_cpu, a.c_out, a.refresh, k_max=a.k_max, tie_break=a.tie,
              l_max=a.l_max, mode=a.mode, beat_max_hz=a.beat_max, vrr=a.vrr)
    if a.json:
        print(json.dumps(d.as_dict(), indent=1, ensure_ascii=False))
    else:
        print("tie_break=%s  mode=%s  refresh=%.0f Hz  k_max=%d" % (a.tie, a.mode, a.refresh, a.k_max))
        print(d)
    return 0


def cmd_replay(a):
    results = []
    for p in a.paths:
        logs = list(a.log or ())
        if a.logs_dir:
            logs += match_logs(p, a.logs_dir)
        r = replay(p, probe_free_hz=a.probe_free, tie_break=a.tie, l_max=a.l_max,
                   refresh=a.refresh, k_max=a.k_max, log_paths=logs,
                   f_cpu_from=a.f_cpu_from)
        if logs:
            r["log"] = [os.path.basename(x) for x in logs]
        results.append(r)

    if a.json:
        print(json.dumps(results, indent=1, ensure_ascii=False))
        return 0 if all("error" not in r for r in results) else 1

    print("== 回放：按清装模型，历史每一组会选哪个 k（tie_break=%s，L_max=%.2f）==\n"
          % (a.tie, a.l_max))
    print("| 目录 | k 实测 | 窗数 | c_in ms (口径) | p95/p25 | c_out ms | f 实测 | f_cpu | 求解 k | 结果 |")
    print("|---|---|---|---|---|---|---|---|---|---|")
    bad = 0
    for r in results:
        if "error" in r:
            bad += 1
            print("| %s | - | %d | - | - | - | - | - | - | %s |"
                  % (r["dir"], r.get("n_windows", 0), r["error"]))
            continue
        s = r["solver"]
        print("| %s | %d (%s) | %d | %.2f (%s) | %s | %s | %s | %s | %d | %s |"
              % (r["dir"], r["k_actual"], r["k_windows"], r["n_windows"],
                 r["c_in_ms"], r["c_in_src"].split()[0],
                 _fmt(r.get("p95_over_p25"), "%.2f"), _fmt(r["c_out_ms"]),
                 _fmt(r["f_actual"], "%.1f"), _fmt(r["f_cpu_hz"], "%.1f"),
                 s["k"], {"same": "一致", "differs": "**不同**",
                          "no smooth answer": "120 Hz 无解"}[r["verdict"]]))

    if a.verbose:
        print()
        for r in results:
            if "error" in r:
                continue
            print("--- %s  (k_max=%d, f_cpu=%s)" % (r["dir"], r["k_max"],
                                                    _fmt(r["f_cpu_hz"], "%.2f")))
            for row in r["solver_rows"]:
                print("    k=%d f=%5.2f L_r=%.3f L_c=%.3f  %s"
                      % (row["k"], row["f"], row["l_r"], row["l_c"], row["why"]))
            print("    => %s" % r["solver"]["reason"])
    return 0 if bad == 0 else 1


def main(argv=None):
    ap = argparse.ArgumentParser(description="清装决策层的纯函数求解器 + 历史回放")
    sub = ap.add_subparsers(dest="cmd")

    s = sub.add_parser("solve", help="给一组容量数字，返回决策")
    s.add_argument("--c-in", type=float, required=True, help="渲染卡 ms/输入帧（R6）")
    s.add_argument("--f-cpu", type=float, default=None, help="游戏自己的能力（probe 自由速率）")
    s.add_argument("--c-out", type=float, default=0.0, help="消费卡 ms/输出帧")
    s.add_argument("--refresh", type=float, default=120.0)
    s.add_argument("--k-max", type=int, default=K_MAX)
    s.add_argument("--l-max", type=float, default=L_MAX)
    s.add_argument("--tie", choices=("min_k", "max_margin"), default="min_k")
    s.add_argument("--mode", choices=("pin", "free"), default="pin")
    s.add_argument("--beat-max", type=float, default=None, help="free 模式的节拍上限 Hz")
    s.add_argument("--vrr", action="store_true",
                   help="显示器跟随输出（G-Sync/FreeSync）：C 不必等于面板刷新")
    s.add_argument("--json", action="store_true")
    s.set_defaults(func=cmd_solve)

    r = sub.add_parser("replay", help="对 metrics 目录回放")
    r.add_argument("paths", nargs="+")
    r.add_argument("--log", action="append", default=None,
                   help="consumer 日志（解析 probe 自由速率）；可重复")
    r.add_argument("--logs-dir", default=None,
                   help="df_test\\logs 目录：按时间戳自动配对本次运行的日志")
    r.add_argument("--probe-free", type=float, default=None,
                   help="直接给 f_cpu，覆盖数据里的 probe")
    r.add_argument("--f-cpu-from", choices=("auto", "observed"), default="auto",
                   help="observed：没有 probe 时用观测输入率（f_actual）当 f_cpu 的上界假设")
    r.add_argument("--refresh", type=float, default=None)
    r.add_argument("--k-max", type=int, default=None)
    r.add_argument("--l-max", type=float, default=L_MAX)
    r.add_argument("--tie", choices=("min_k", "max_margin"), default="min_k")
    r.add_argument("--json", action="store_true")
    r.add_argument("--verbose", action="store_true")
    r.set_defaults(func=cmd_replay)

    a = ap.parse_args(argv)
    if not getattr(a, "func", None):
        ap.print_help()
        return 2
    return a.func(a)


if __name__ == "__main__":
    raise SystemExit(main())
