#!/usr/bin/env python3
"""时序链模型：把"谁等谁"写对，才能预测 pframe / kd / 切档这三种代价。

`sim.py` 的 Game 是"每 period 产一帧"，与我们的等待无关，所以它预测错过三件事：
pframe 高估 2×、kd=1 饿死游戏、切档 2–4 窗代价。本模型显式建模因果：

    渲染 render_ms → Present（被 credit/深度门挡住，wait = 实际阻塞）→ 下一帧何时开始渲染
    ★ 管线深度 depth：引擎可以领先 Present 若干帧，于是 wait 与 render **重叠**
      （depth=1 严格串行 → wait 可加；depth=2 → 减 wait 会高估，正是真机的 2×）

参数全部有真机来源（SCENARIO_MODEL §3）：render_ms←I_game_ms、depth←pframe 高估倍数、
kd/burst←producer、call_us←K_interp_call_us、degrade←first_clean、phase←切档后首批 out_vb。

输出与真机同构（windows/frames/events.jsonl），所以 df_switch.py / df_smooth.py 可以直接读。

用法：
    python3 tests/df_sandbox/timeline.py --render-ms 16.7 --depth 2 --switch 20:3 --mode immediate
    python3 tests/df_sandbox/timeline.py ... --mode choreographed --emit /tmp/tl
"""
import argparse
import json
import math
import os


class P(object):
    def __init__(self, **kw):
        self.R = kw.get("R", 120.0)
        self.render_ms = kw.get("render_ms", 16.7)
        self.depth = kw.get("depth", 2)       # 引擎可领先 Present 几帧
        self.k0 = kw.get("k0", 2)
        self.kmax = kw.get("kmax", 4)
        self.kd = kw.get("kd", 2)
        self.burst = kw.get("burst", 1.0)
        self.call_us = kw.get("call_us", 800.0)
        self.degrade = kw.get("degrade", 2)
        self.phase = kw.get("phase", 1)
        self.quiesce_ms = kw.get("quiesce_ms", 300.0)
        self.T = kw.get("T", 60.0)


def load_trace(dirpath):
    """从真机的 metrics 目录取"场景"：1 Hz 的 I_game_ms（真实速率剖面）+ k_switch 时刻。

    为什么是 1 Hz：`I_game_ms` 是 windows.jsonl 里的窗口均值；逐帧的*自由*帧时间只在
    探针窗口里才有（350 ms/8 s），所以逐帧轨迹不能用它冒充。速率剖面 + 实测 jitter
    足以复现"波动场景"，而"render 与 wait 怎么分离"要靠专门的高分辨率 trace（见文档）。
    """
    import os
    prof, sw = [], []
    wpath = os.path.join(dirpath, "windows.jsonl")
    if os.path.exists(wpath):
        rows = [json.loads(l) for l in open(wpath, errors="ignore") if l.strip()]
        rows.sort(key=lambda r: r.get("t_ms", 0))
        for r in rows:
            ms = r.get("I_game_ms") or 0
            if ms and ms > 1.0:
                prof.append((float(r["t_ms"]) / 1000.0, float(ms)))
    epath = os.path.join(dirpath, "events.jsonl")
    if os.path.exists(epath):
        for e in (json.loads(l) for l in open(epath, errors="ignore") if l.strip()):
            if e.get("kind") == "k_switch":
                try:
                    k = int(str(e.get("why", "0->0")).split("->")[-1])
                except ValueError:
                    k = int(e.get("v") or 0)
                if k:
                    sw.append((float(e["t_ms"]) / 1000.0, k))
    return prof, sw


class TL(object):
    def __init__(self, p, switches, mode="immediate", profile=None):
        self.p, self.mode = p, mode
        self.profile = profile or []      # [(t_s, render_ms)] 真机速率剖面
        self.pi = 0
        self.switches = sorted(switches)       # [(t_s, k)]
        self.V = 1000.0 / p.R
        self.k = p.k0
        self.tokens = 1.0
        self.tick_next = 0.0
        self.vb_prev = None
        self.pending = 0
        self.t = 0.0
        self.render_end = 0.0
        self.ready = False
        self.present_t = []
        self.batches = []
        self.events = []
        self.pub = 0
        self.degrade_left = 0
        self.degrade_k = p.k0
        self.blocked = False                   # choreographed P1：停发牌
        self.sw = None

    def vb(self, t):
        return int(math.floor(t / self.V))

    def ev(self, kind, **kw):
        d = {"t_ms": self.t, "kind": kind}
        d.update(kw)
        self.events.append(d)

    def commit(self, to_k):
        from_k = self.k
        self.ev("k_switch", why="%d->%d" % (from_k, to_k), v=float(to_k))
        self.ev("fg_call", us=self.p.call_us)
        self.degrade_k = self.k
        self.degrade_left = self.p.degrade
        self.k = to_k
        if self.mode == "immediate":
            # 现状：tick 就地改周期并重锚到"下一个 vblank + phase"，会在第一次
            # 新批次里留下 phase+1 个 vblank 的空洞（真机 hold 4/5 就是这么来的）。
            self.tick_next = (self.vb(self.t) + 1 + int(self.p.phase)) * self.V
        else:
            # T1：让**第一批判**正好跨 k_new 个 vblank —— 以上一批的 vblank 为锚，
            # 而不是"从现在起跳"。这就是"摆动批次"最省的做法：没有空洞。
            if self.vb_prev is None:
                self.tick_next = (self.vb(self.t) + 1) * self.V
            else:
                nxt = (self.vb_prev + to_k) * self.V
                while nxt <= self.t:                     # 已过去就再推一个周期
                    nxt += to_k * self.V
                self.tick_next = nxt
        self.t += self.p.call_us / 1000.0      # 调用本身的 stall（Present 路径）

    def request(self, to_k):
        if self.mode == "immediate":
            self.commit(to_k)
        else:
            self.sw = {"to": to_k, "t0": self.t, "drained": False, "boundary": 0.0}


    def run(self):
        p, V = self.p, self.V
        sw = list(self.switches)
        target = p.R / self.k
        while self.t < p.T * 1000.0:
            # --- 真实速率剖面：每秒切一次 render_ms（波动场景的"真值"）
            if self.profile:
                ts = self.t / 1000.0
                while self.pi + 1 < len(self.profile) and self.profile[self.pi + 1][0] <= ts:
                    self.pi += 1
                p.render_ms = min(200.0, max(4.0, self.profile[self.pi][1]))

            # --- 计划中的切档请求
            while sw and self.t >= sw[0][0] * 1000.0:
                self.request(sw.pop(0)[1])

            # --- choreographed P1/P2：先把 credit 换成新速率（**不停牌**，保持管线有 1 帧），
            #     等积压排到 ≤1，再在 vblank 边界提交 k。停牌会在排空时制造空洞，
            #     所以 P1 只改目标速率，不 block。
            if self.sw is not None:
                s = self.sw
                if not s["drained"]:
                    target = p.R / s["to"]
                    if self.pending <= 1 or self.t - s["t0"] > p.quiesce_ms:
                        s["drained"] = True
                        s["boundary"] = (self.vb(self.t) + 1) * V
                elif self.t >= s["boundary"]:
                    to_k = s["to"]
                    self.sw = None
                    self.commit(to_k)
                    target = p.R / self.k
            else:
                self.blocked = False
                target = p.R / self.k

            # --- 游戏：渲染完成 -> 可发布
            if not self.ready and self.t >= self.render_end:
                self.ready = True

            # --- credit（P1 期间不发牌）
            if not self.blocked:
                self.tokens = min(p.burst, self.tokens + target / 1000.0)

            # --- 发布（credit + 深度门）
            if self.ready and not self.blocked and self.tokens >= 1.0:
                if not (p.kd > 0 and self.pending >= p.kd):
                    self.tokens -= 1.0
                    self.pub += 1
                    self.pending += 1
                    self.present_t.append(self.t)
                    self.ready = False
                    # 管线：引擎可领先 Present 的帧数 = depth。
                    #   depth=1 -> 下一帧在 Present 之后开始（wait 可加）
                    #   depth>=2 -> 与 wait 重叠（减 wait 会高估，真机就是 2×）
                    start = self.render_end if len(self.present_t) <= p.depth else self.t
                    self.render_end = max(start, self.render_end) + p.render_ms

            # --- 消费者 tick
            if self.t >= self.tick_next:
                vbn = self.vb(self.t)
                if self.pending > 0:
                    self.pending -= 1
                    # k 记的是**已生效的新倍率**；切档后的前几批仍然按旧周期出（emitted 少），
                    # 于是 out_vb(=旧周期) != k(=新倍率) —— 这正是真机 M8_alt 记的东西。
                    hold = 1 if self.vb_prev is None else max(1, vbn - self.vb_prev)
                    self.batches.append({"t_ms": self.t, "k": self.k,
                                         "out_vb": int(hold), "phase": (self.t % V) / V,
                                         "emitted": (self.degrade_k if self.degrade_left > 0
                                                     else self.k)})
                    self.vb_prev = vbn
                    if int(self.t / 1000.0) != int((self.t - 1.0) / 1000.0):
                        self.ev("decision", pending=float(self.pending),
                                f_cap=1000.0 / self.p.render_ms, k=self.k)
                    if self.degrade_left > 0:
                        self.degrade_left -= 1
                # v0.1.3：切档后**仍按旧周期走**若干批 —— 真机就是这样（相位没落定，
                # hold 被打散 2–4 个窗口）。只建模"一个空洞"会把切档代价严重低估。
                self.tick_next += (self.degrade_k if self.degrade_left > 0 else self.k) * V
                if self.tick_next < self.t + 1.0:
                    self.tick_next = self.t + self.k * V
            self.t += 1.0
        return self.batches, self.events

    # ---------------------------------------------------------------- 输出
    def emit(self, outdir):
        os.makedirs(outdir, exist_ok=True)
        with open(os.path.join(outdir, "frames.jsonl"), "w") as f:
            for b in self.batches:
                f.write(json.dumps(b) + "\n")
        with open(os.path.join(outdir, "events.jsonl"), "w") as f:
            for e in self.events:
                f.write(json.dumps(e) + "\n")
        rows, w = [], 0.0
        dur = self.p.T * 1000.0
        while w < dur:
            sel = [b for b in self.batches if w <= b["t_ms"] < w + 1000.0]
            hold, alt = [0] * 5, 0
            for b in sel:
                hold[min(5, b["out_vb"]) - 1] += 1
                if b["out_vb"] != b["k"]:
                    alt += 1
            rows.append({"t_ms": w, "k": self.k, "refresh_hz": self.p.R,
                         "K_pending": 0, "M8_alt": alt,
                         "M5_hold1": hold[0], "M5_hold2": hold[1], "M5_hold3": hold[2],
                         "M5_hold4": hold[3], "M5_hold5p": hold[4],
                         "K_interp_call_us": self.p.call_us if w == 0 else 0,
                         "T3_pub_to_present_p50_us": 0, "I_game_ms": self.p.render_ms})
            w += 1000.0
        with open(os.path.join(outdir, "windows.jsonl"), "w") as f:
            for r in rows:
                f.write(json.dumps(r) + "\n")
        return outdir


def main():
    ap = argparse.ArgumentParser(description="时序链模型（深度/credit/FG 换档成本/相位）")
    ap.add_argument("--render-ms", type=float, default=16.7)
    ap.add_argument("--depth", type=int, default=2)
    ap.add_argument("--kd", type=int, default=2)
    ap.add_argument("--call-us", type=float, default=800.0)
    ap.add_argument("--degrade", type=int, default=2)
    ap.add_argument("--phase", type=int, default=1)
    ap.add_argument("--switch", action="append", default=[], help="t_seconds:k，可重复")
    ap.add_argument("--mode", default="immediate", choices=["immediate", "choreographed"])
    ap.add_argument("--seconds", type=float, default=60.0)
    ap.add_argument("--emit", default="")
    ap.add_argument("--trace", default="", help="真机 metrics 目录：用它的 I_game_ms 剖面 + k_switch 时刻")
    a = ap.parse_args()
    prof = []
    sw = []
    if a.trace:
        prof, sw = load_trace(a.trace)
        if prof:
            a.seconds = min(a.seconds, prof[-1][0]) if a.seconds else prof[-1][0]
    for s in a.switch:
        t, k = s.split(":")
        sw.append((float(t), int(k)))
    p = P(render_ms=a.render_ms, depth=a.depth, kd=a.kd, call_us=a.call_us,
          degrade=a.degrade, phase=a.phase, T=a.seconds or 60.0)
    tl = TL(p, sw, a.mode, profile=prof)
    batches, _ = tl.run()
    holds = {}
    for b in batches:
        holds[b["out_vb"]] = holds.get(b["out_vb"], 0) + 1
    print("%-12s depth=%d render=%.1fms switches=%s | batches=%d hold=%s" %
          (a.mode, a.depth, a.render_ms, sw, len(batches), dict(sorted(holds.items()))))
    if a.emit:
        tl.emit(a.emit)
        print("emitted ->", a.emit)


if __name__ == "__main__":
    main()
