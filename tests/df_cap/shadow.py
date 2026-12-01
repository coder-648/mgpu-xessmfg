#!/usr/bin/env python3
"""影子模式：用**真实** windows.jsonl 对比"现在的决策"与"AIMD 闭环决策"。

为什么这样比是公平的
--------------------
windows.jsonl 记录的是**当时的 k** 造成的观测。做反事实对比时只用与 k 无关的量：
`own_hz` = 1000 / (I_game_ms - bp_wait_ms)，即"扣掉我们自己的等待之后，游戏自己的
节奏"（删失下界，但对**所有策略**是同一个数）。然后对所有策略用同一条植物模型：

    f(policy) = min(own_hz, R / k_policy)      # credit 把输入压到 R/k
    content   = k_policy * f(policy)           # 每秒多少张不同画面

用法
----
    python3 tests/df_cap/shadow.py <metrics_dir|collect_dir|windows.jsonl> [...]
    python3 tests/df_cap/shadow.py --self-test
"""
import json
import math
import os
import sys

R_DEFAULT = 120.0
KMAX = 4
KMIN = 2


def load_rows(path):
    """接受 windows.jsonl、session 目录或 collect 目录（递归找一个）。"""
    if os.path.isdir(path):
        cand = os.path.join(path, "windows.jsonl")
        if os.path.isfile(cand):
            return _read(cand)
        for root, _dirs, files in os.walk(path):
            if "windows.jsonl" in files:
                return _read(os.path.join(root, "windows.jsonl"))
        raise SystemExit("no windows.jsonl under " + path)
    return _read(path)


def _read(p):
    out = []
    for line in open(p, encoding="utf-8", errors="replace"):
        line = line.strip()
        if not line:
            continue
        try:
            out.append(json.loads(line))
        except Exception:
            continue
    return out


def series(rows, c_hz=R_DEFAULT):
    out = []
    for r in rows:
        ig = r.get("I_game_ms") or 0.0
        wait_ms = (r.get("K_bp_wait_us") or 0.0) / 1000.0
        if ig <= 1.0:
            continue
        own_hz = 1000.0 / max(1.0, ig - wait_ms)
        k = int(r.get("k") or 0)
        if k <= 0:
            continue
        f_ach = 1000.0 / ig          # 日志里**真实达成**的输入率（含 pacer 的锁）
        out.append({"t": r.get("t_ms", 0.0) / 1000.0, "own": own_hz,
                    "f_ach": f_ach, "k": k, "content": k * f_ach})
    return out


# ---------------------------------------------------------------- 策略
class Aimd:
    """与 040 的 df_aimd_pick 同构（R31：k 只由 own 决定）。

    need = ceil(low*R/own)：能填满 low*R 所需的最小插帧档。
      need > k -> 升到 need；need < k -> 降一档；相等 -> 不动。
    降档后 own 撑不住新目标 -> 封该档 seal_s 秒。
    （content 只用于统计，不再参与决策 —— 真机 df_36 上它把"pacer 锁"当成了能力不足。）
    """

    def __init__(self, c_hz=R_DEFAULT, k=3, dwell_s=3.0, seal_s=60.0, low=0.97):
        self.c_hz = c_hz
        self.k = k
        self.dwell_s = dwell_s
        self.seal_s = seal_s
        self.low = low
        self.dwell_until = -1e9
        self.seal = {}
        self.switches = 0
        self.pending = None
        self.log = []
        self.lock_n = 0
        self.short_n = 0

    def need(self, own):
        if own <= 1.0:
            return self.k
        return max(KMIN, min(KMAX, int(math.ceil(self.low * self.c_hz / own))))

    def step(self, t, own, content=None, c_eff=None, panel=None):
        """R39：content 迟滞（与 040 的 df_aimd_pick 同构）。"""
        c_eff = self.c_hz * 1.02 if c_eff is None else c_eff
        panel = self.c_hz if panel is None else panel
        if self.pending is not None:
            k0 = self.pending
            self.pending = None
            if (self.k < k0 and content is not None and
                    content < 0.90 * c_eff):
                self.seal[self.k] = t + self.seal_s
        if t < self.dwell_until:
            return self.k
        if content is not None and content > 0.5:
            if content < 0.90 * c_eff:
                self.short_n += 1
            else:
                self.short_n = 0
        newk = self.k
        if content is not None and content > 0.5:
            if content < 0.90 * c_eff:
                if self.short_n >= 2 and self.k < KMAX:
                    newk = self.k + 1
            elif (self.k > KMIN and content >= 0.97 * panel and own > 1.0 and
                  own >= (0.97 * panel) / (self.k - 1) and
                  t >= self.seal.get(self.k - 1, -1e9)):
                newk = self.k - 1
        if newk != self.k:
            self.pending = self.k
            self.switches += 1
            self.log.append((round(t, 1), self.k, newk, round(own, 1)))
            self.k = newk
            self.short_n = 0
            self.dwell_until = t + self.dwell_s
        return self.k


def run_recorded(s, c_hz=R_DEFAULT, mode="perfect"):
    sw, prev = 0, None
    for x in s:
        if prev is not None and x["k"] != prev:
            sw += 1
        prev = x["k"]
    if mode == "achieved":
        c = [min(c_hz, x["content"]) for x in s]
    else:
        c = [min(c_hz, x["k"] * min(x["own"], c_hz / x["k"])) for x in s]
    return {"name": "recorded", "content": c, "switches": sw}


def run_aimd(s, c_hz=R_DEFAULT, mode="perfect", **kw):
    kw.setdefault("k", s[0]["k"])
    kw.pop("mode", None)
    ctl = Aimd(c_hz=c_hz, **kw)
    content, ks = [], []
    for x in s:
        # 锁检测用的是**当前 k 下的**内容（模拟值），与运行时一致
        f_now = (x.get("f_ach", 0.0) if mode == "achieved"
                 else min(x["own"], c_hz / ctl.k))
        k = ctl.step(x["t"], x["own"], min(c_hz, ctl.k * f_now),
                     c_eff=c_hz * 1.02, panel=c_hz)
        ks.append(k)
        c = min(c_hz, k * x.get("f_ach", 0.0)) if mode == "achieved" \
            else min(c_hz, k * min(x["own"], c_hz / k))
        content.append(min(c_hz, c))
    return {"name": "aimd", "content": content, "switches": ctl.switches,
            "k": ks, "log": ctl.log}


def run_oracle(s, c_hz=R_DEFAULT, mode="perfect"):
    content = []
    for x in s:
        best = None
        for k in range(KMIN, KMAX + 1):
            c = (min(c_hz, k * x.get("f_ach", 0.0)) if mode == "achieved"
                 else min(c_hz, k * min(x["own"], c_hz / k)))
            if best is None or c > best[0] + 1e-9 or \
                    (abs(c - best[0]) <= 1e-9 and k < best[1]):
                best = (c, k)
        content.append(best[0])
    return {"name": "oracle", "content": content, "switches": None}


def stats(res, c_hz=R_DEFAULT):
    c = res["content"]
    if not c:
        return {}
    n = len(c)
    return {"windows": n, "switches": res["switches"], "mean": sum(c) / n,
            "bad90": 100.0 * sum(1 for v in c if v < 0.90 * c_hz) / n,
            "bad97": 100.0 * sum(1 for v in c if v < 0.97 * c_hz) / n,
            "worst": min(c)}


def show(path):
    rows = load_rows(path)
    s = series(rows)
    if not s:
        print("  (no usable windows)\n")
        return
    own = sorted(x["own"] for x in s)
    print(os.path.basename(os.path.normpath(path)))
    print("  own: p10=%.1f p50=%.1f p90=%.1f fps" % (
        own[len(own) // 10], own[len(own) // 2], own[9 * len(own) // 10]))
    hdr = "  %-24s %5s %7s %7s %7s %8s %8s" % (
        "policy", "win", "switch", "mean", "worst", "bad<90%", "bad<97%")
    for mode, label in (("perfect", "A) 假设 pacer 无锁（credit 达成）"),
                        ("achieved", "B) 用日志里的真实输入（含锁）")):
        print("  " + label)
        print(hdr)
        for res in (run_recorded(s, mode=mode), run_aimd(s, mode=mode),
                    run_oracle(s, mode=mode)):
            st = stats(res)
            sw = "-" if st["switches"] is None else st["switches"]
            print("  %-24s %5d %7s %7.1f %7.1f %7.1f%% %7.1f%%" % (
                res["name"], st["windows"], sw, st["mean"], st["worst"],
                st["bad90"], st["bad97"]))
    print()


# ---------------------------------------------------------------- 自检
def self_test():
    ok = True

    def chk(cond, msg):
        nonlocal ok
        print(("  [ ok ] " if cond else "  [FAIL] ") + msg)
        ok = ok and cond

    # 1) 恒定 59 fps：应停在 k=2（118 > 0.97R）
    s = [{"t": i, "own": 59.0, "k": 3} for i in range(60)]
    r = run_aimd(s)
    chk(r["k"][-1] == 2 and r["switches"] <= 1,
        "恒定 59 -> k=2（换档 %d 次，末拍 %d）" % (r["switches"], r["k"][-1]))
    chk(min(r["content"]) >= 0.97 * 120,
        "content 全程 >=117（最小 %.1f）" % min(r["content"]))

    # 2) 恒定 40 fps：k=3 正好 120，不许动
    s = [{"t": i, "own": 40.0, "k": 3} for i in range(60)]
    r = run_aimd(s, k=3)
    chk(r["switches"] == 0 and r["k"][-1] == 3,
        "恒定 40 -> 保持 k=3（换档 %d 次）" % r["switches"])

    # 3) 掉到 24 fps：升到 k=4（96）并停住
    s = ([{"t": i, "own": 59.0, "k": 2} for i in range(20)] +
         [{"t": 20 + i, "own": 24.0, "k": 2} for i in range(40)])
    r = run_aimd(s, k=2)
    chk(r["k"][-1] == 4, "掉到 24 -> k=4（末拍 %d）" % r["k"][-1])
    chk(r["switches"] <= 2, "掉档 2 步内到顶（换档 %d 次）" % r["switches"])
    # 24 fps 的物理天花板就是 k=4 -> 96（80%），这里只要求"立刻到天花板"
    chk(abs(r["content"][-1] - 96.0) < 0.5, "末拍 content=%.1f（24x4 的天花板）" % r["content"][-1])

    # 4) 57 fps 在 k=3：need = ceil(116.4/57) = 3 -> 不动
    s = [{"t": i, "own": 57.0, "k": 3} for i in range(60)]
    r = run_aimd(s, k=3)
    chk(r["k"][-1] == 3 and r["switches"] == 0,
        "57 fps -> 保持 k=3（换档 %d 次）" % r["switches"])


    print("\nself-test:", "PASS" if ok else "FAIL")
    return 0 if ok else 1


def sweep(paths):
    """参数扫描：只扫 low（R31 起 margin/confirm 已不存在）。"""
    print("  %-8s %6s %8s %7s %8s" % ("low", "sw", "mean", "worst", "bad<90%"))
    for low in (0.85, 0.90, 0.93, 0.97):
        sw = mean = worst = bad = 0.0
        n = 0
        for p in paths:
            s = series(load_rows(p))
            if not s:
                continue
            r = run_aimd(s, mode="achieved", low=low)
            st = stats(r)
            sw += st["switches"]; mean += st["mean"] * st["windows"]
            worst += st["worst"]; bad += st["bad90"] * st["windows"]
            n += st["windows"]
        if n:
            print("  %-8.2f %6.0f %8.1f %7.1f %7.1f%%" % (
                low, sw, mean / n, worst / len(paths), bad / n))


if __name__ == "__main__":
    if len(sys.argv) > 2 and sys.argv[1] == "--sweep":
        print("AIMD sweep (mode B: real achieved input)")
        sweep(sys.argv[2:])
        sys.exit(0)
    if len(sys.argv) < 2 or sys.argv[1] == "--self-test":
        sys.exit(self_test())
    print("shadow: AIMD vs recorded   (content = k * min(own, R/k), own = 1000/(I_game-wait))\n")
    for p in sys.argv[1:]:
        show(p)
