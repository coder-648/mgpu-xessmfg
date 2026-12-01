#!/usr/bin/env python3
"""闭环沙盒：把「游戏速率 → credit → 消费者节拍 → 面板 vblank → 控制器」跑成一个
按毫秒推进的模型，用来在**不启动游戏**的情况下量化动态场景的表现。

为什么需要它（这是本文档存在的理由）：

  真机日志里**没有真值**。`f_cap` 是探针测出来的、`k` 是控制器选的、`hold` 是结果，
  但"游戏在这一秒本来能跑多少"只有控制器知道（而它可能测错）。于是：

    * "动态场景差"无法归因：是探针没跟上（测量），还是 k 只有三档（设计）？
    * 改死区/周期/中位数要跑 50 分钟真机，一轮只回答一个问题；
    * 换档震荡是 1/180 s 量级的现象，真机上很难重现同一个波形。

  沙盒把真值 `f_true(t)` 拿在手里，因此可以同时回答：

      1. 同一场景、**完美测量**（f_cap = f_true）下的表现   -> 暴露设计缺陷
      2. 同一场景、**真实测量**（350 ms 探针 / 8 s / 中位数）-> 暴露测量缺陷

  两者之差就是"测量/实现"的账，剩下的就是"设计"的账。

模型边界（必须说清楚，否则会过度信任它）：

    * 建模了：游戏产帧、credit 令牌桶（速率 C/k、1 ms 量化）、深度门（kd）、
      消费者固定 tick、面板 vblank 整数化、hold/slip、waitShare EMA、探针
      （350 ms、≥8 帧、±15% 接受）、16 帧中位数、死区、单步换档、dwell、裁决回滚。
    * **没有**建模：XeFG 内部 pacer（k 张怎么铺在一个 tick 里）、GPU 成本/忙时闸门、
      相位漂移、颜色/HUD 链路、1x/画质阶梯。所以它判"控制策略"，不判"画面"。
    * 与真机的关系是**趋势与量级**，不是逐帧复现；结论要回真机验一次。

策略名（`--policy`）：
    current        = 0.1.9 的估计器（探针数个数 + 16 点中位数）——**legacy**，只作对照
    fix_est        = 0.1.10 起的出厂行为（探针端点差分 + 输入速率跨度）
    fix_band       = 死区 0.95/0.99（未出厂）
    fix_beat_hyst  = beat 保持阈值 +3（未出厂）
    fix_median3    = f_cap 取 3 样本中位数（**已被证伪**：滞后，内容率下降）

用法：
    python3 tests/df_sandbox/sim.py --list
    python3 tests/df_sandbox/sim.py --scenario wave_slow --policy current
    python3 tests/df_sandbox/sim.py --scenario wave_slow --measure perfect
    python3 tests/df_sandbox/sim.py --scenario beat55 --policy fix_beat_hyst --json
"""
import argparse
import json
import math
import random
import statistics as st

R_HZ = 120.0


class Policy(object):
    """默认值与 160_main.inc 的现状一一对应；改这里 = 改被测策略。"""

    def __init__(self, **kw):
        self.up = kw.get("up", 0.97)                 # 上调：k·f < up·R
        self.down = kw.get("down", 0.98)             # 下调：(k-1)·f >= down·R
        self.kmax = kw.get("kmax", 4)
        self.kmin = kw.get("kmin", 2)
        self.probe_period_ms = kw.get("probe_period_ms", 8000)
        self.probe_ms = kw.get("probe_ms", 350)
        self.probe_ttl_extra_ms = kw.get("probe_ttl_extra_ms", 15000)
        self.probe_accept_pct = kw.get("probe_accept_pct", 0.15)
        self.probe_est = kw.get("probe_est", "count")   # count | endpoint
        self.median_est = kw.get("median_est", "median")  # median | mean | span
        self.median_n = kw.get("median_n", 16)
        self.dwell_ms = kw.get("dwell_ms", 3000)
        self.judge_ms = kw.get("judge_ms", 1500)
        self.fc_mode = kw.get("fc_mode", "single")   # single | median3 | per_frame
        self.beat_max = kw.get("beat_max", 0)
        self.beat_keep_extra = kw.get("beat_keep_extra", 0)   # 候选修复：保持阈值 +N
        self.kd = kw.get("kd", 2)
        # v0.1.22（R20）：消费卡成本。每个批次（k 张输出）花 cons_a + cons_b·k ms；
        # 超过 tick（k·V）时消费者跟不上 -> tick 被拉长、输出掉（物理的 A11/A18b）。
        self.cons_a_ms = kw.get("cons_a_ms", 0.0)
        self.cons_b_ms = kw.get("cons_b_ms", 0.0)
        self.kd_min = kw.get("kd_min", 1)            # 现状允许 1（D3 的坑）
        self.queue = kw.get("queue", 1)
        self.use_judge = kw.get("use_judge", True)
        self.use_deadband = kw.get("use_deadband", True)


def _sine(base, amp, period_s):
    return lambda t: base + amp * math.sin(2.0 * math.pi * t / period_s)


SCENARIOS = {
    "wave_slow": dict(f=_sine(52.0, 8.0, 25.0), note="52+-8 Hz, 25 s period (F1 equivalent)"),
    "wave_fast": dict(f=_sine(52.0, 8.0, 6.0), note="52+-8 Hz, 6 s period (faster than probe)"),
    "wave_edge": dict(f=_sine(60.0, 2.0, 10.0), note="60+-2 Hz crossing 58.2/58.8"),
    "step_down": dict(f=lambda t: 60.0 if t < 30 else 30.0, note="60->30 at 30 s"),
    "step_up": dict(f=lambda t: 30.0 if t < 30 else 60.0, note="30->60 at 30 s"),
    "beat55": dict(f=lambda t: 55.0, note="constant 55 (beat exact edge)"),
    "beat56": dict(f=lambda t: 56.0, note="constant 56 (beat: probe reads 20 pubs = 57.1)"),
    "combat": dict(f=lambda t: 60.0 if int(t / 12) % 2 == 0 else 45.0, note="60<->45 every 12 s"),
}



class Sim(object):
    def __init__(self, scenario, policy, measure="real", seed=0, duration_s=120.0):
        self.sc = SCENARIOS[scenario] if isinstance(scenario, str) else scenario
        self.p = policy
        self.measure = measure            # real | perfect
        self.seed = seed
        self.rng = random.Random(seed)
        self.T = duration_s * 1000.0      # 毫秒（主循环的步长单位）
        self.V = 1000.0 / R_HZ

        # 控制面
        self.k = 2
        self.target_rate = R_HZ / self.k
        self.state = 0
        self.dwell_until = -1.0
        self.pending_chg = None
        self.steps = {}
        self.last_decision = -1.0
        self.fc_hist = []

        # 测量
        self.probe_free = 0.0
        self.probe_free_ms = -1e9
        self.probe_until = -1.0
        self.probe_start_ms = -1e9     # 窗口起点（物理桥用来做欠供归因门）
        self.probe_end_ms = -1e9       # 窗口闭合时刻
        self.probe_pub0 = 0
        self.probe_t0 = 0.0
        self.probe_pend = 0.0
        self.probe_samples = []
        self.probe_first_t = None
        self.probe_last_t = None
        self.ring = []
        self.ring_ts = []
        self.pub_ring = []          # (t, wait_ms) —— per-frame 自由速率重建用
        self.wait_ema_ms = 0.0

        # 生产 / 消费
        self.tokens = 1.0
        self.pub = 0
        self.pres = 0
        self.game_ready = False
        self.game_next = 0.0
        self.tick_next = 0.0
        self.last_pub_t = 0.0
        self.last_acc_pub = None

        # 统计
        self.batches = []                 # (t, k, hold)
        self.vb_prev = None
        self.switches = 0
        self.switch_times = []
        self.reverts = 0
        self.gaps = 0
        self.cons_limited = 0
        self.lat = []
        self.log = []                     # (t, f_cap, src, k, wait)

    # ------------------------------------------------------------ helpers
    def f_true(self, t_s):
        return max(5.0, self.sc["f"](t_s))

    def vb_now(self, t):
        return int(math.floor(t / self.V))

    def out_hz(self, t0, t1, k):
        if t1 <= t0:
            return 0.0
        n = sum(1 for (bt, _k, _h) in self.batches if t0 < bt <= t1)
        return n * k * 1000.0 / (t1 - t0)

    def hold_bucket(self, n):
        return min(6, max(1, n))

    # ------------------------------------------------------------ 决策
    def decide(self, t):
        """每秒一次：状态机 -> f_cap -> 死区单步 -> beat -> 驻留/裁决。"""
        self.last_decision = t
        p = self.p
        f_est = 0.0
        n_ts = len(self.ring_ts)
        if p.median_est == "span" and n_ts >= 5:
            span = self.ring_ts[-1] - self.ring_ts[0]
            f_est = (n_ts - 1) * 1000.0 / span if span > 0 else 0.0
        elif len(self.ring) >= 4:
            if p.median_est == "mean":
                f_est = 1000.0 / (sum(self.ring) / len(self.ring))
            else:
                f_est = 1000.0 / st.median(self.ring)
        have_rate = f_est > 1.0
        probe_fresh = (self.probe_free > 1.0 and
                       (t - self.probe_free_ms) < (p.probe_period_ms + p.probe_ttl_extra_ms))
        target = R_HZ / max(2, self.k)
        wait_share = (self.wait_ema_ms * 1e-3 * f_est) if f_est > 1.0 else -1.0

        limiting = wait_share >= 0.0 and wait_share > (0.10 if self.state == 2 else 0.15)
        if not have_rate and not probe_fresh:
            st_ = 0
        elif limiting:
            st_ = 2
        elif have_rate and not probe_fresh and 0.0 <= wait_share < 0.15 and f_est < 0.95 * target:
            st_ = 3
        else:
            st_ = 1
        self.state = st_

        f_cap, src = 0.0, "none"
        if p.fc_mode == "per_frame" and len(self.pub_ring) >= 3:
            # f_free ≈ 1 / (Δt_pub − wait)：把**我们自己加的等待**减掉，剩下的就是游戏本来
            # 会用的帧时间。只有 depth gate 生效（游戏真的被挡住）时成立。
            est = []
            for (t1, w1), (t0, _w0) in zip(self.pub_ring[-3:], self.pub_ring[-4:-1]):
                dt = t1 - t0
                if dt > w1 + 1.0:
                    est.append(1000.0 / (dt - w1))
            if est:
                f_cap, src = st.median(est), "pframe"
        if st_ != 0 and f_cap <= 0.0:
            if probe_fresh:
                f_cap, src = self.probe_free, "probe"
            elif f_est > 1.0 and st_ != 2:
                f_cap, src = f_est, "median"
        if p.fc_mode == "median3" and f_cap > 0.0:
            self.fc_hist = (self.fc_hist + [f_cap])[-3:]
            f_cap, src = st.median(self.fc_hist), src + "+med3"

        self.log.append((t, round(f_cap, 2), src, self.k, round(wait_share, 2)))
        if f_cap <= 1.0:
            return

        kb = min(p.kmax, max(p.kmin, self.k))
        if p.use_deadband:
            if kb * f_cap < R_HZ * p.up:
                k_new = kb + 1
            elif kb > p.kmin and (kb - 1) * f_cap >= R_HZ * p.down:
                k_new = kb - 1
            else:
                k_new = kb
        else:
            k_new = int(math.ceil(R_HZ / f_cap))
        k_new = min(p.kmax, max(p.kmin, k_new))

        # beat-first：现状是"每拍用单样本 f 重算一次"，没有迟滞。
        # 候选修复（beat_keep_extra>0）只放宽"**已经**在 k_lo 上"的保持条件 ——
        # 放宽"进入"条件反而会把阈值推到噪声更大的位置（实测会更容易翻）。
        if p.beat_max > 0 and probe_fresh and self.probe_free > 1.0:
            k_lo = int(math.floor(R_HZ / self.probe_free))
            k_lo = min(p.kmax, max(p.kmin, k_lo))
            if k_lo < k_new:
                repeats = R_HZ - k_lo * self.probe_free
                limit = p.beat_max + (p.beat_keep_extra if self.k == k_lo else 0)
                if repeats <= limit + 1e-9:
                    k_new = k_lo

        if k_new != self.k and self.steps.get(k_new, 0) > t:
            k_new = self.k
        if k_new != self.k and t < self.dwell_until:
            k_new = self.k

        if k_new != self.k:
            from_k = self.k
            self.switches += 1
            self.switch_times.append(t)
            self.dwell_until = t + p.dwell_ms
            rate_decision = (p.beat_max == 0)
            if p.use_judge and rate_decision:
                self.pending_chg = dict(from_k=from_k, to_k=k_new, t0=t,
                                        out_before=self.out_hz(t - 1000.0, t, from_k))
            else:
                self.pending_chg = None
            self.k = k_new
            self.target_rate = R_HZ / self.k

        c = self.pending_chg
        if c is not None and t >= c["t0"] + p.judge_ms:
            self.pending_chg = None
            out_after = self.out_hz(c["t0"], t, c["to_k"])
            err_b = max(0.0, R_HZ - c["out_before"])
            err_a = max(0.0, R_HZ - out_after)
            if c["to_k"] > c["from_k"]:
                ok = (err_b <= 0.02 * R_HZ) or ((out_after - c["out_before"]) >= 0.3 * err_b)
            else:
                ok = err_a <= max(0.02 * R_HZ, 0.93 * err_b)
            if not ok:
                self.reverts += 1
                self.steps[c["from_k"]] = t + 3000.0
                self.k = c["from_k"]
                self.target_rate = R_HZ / self.k
                self.switches += 1
                self.switch_times.append(t)


    # ------------------------------------------------------------ 主循环
    def run(self):
        p, T, V = self.p, self.T, self.V
        t = 0.0
        ready_since = None
        q = []                      # 已发布、未被消费的帧的发布时刻（FIFO）
        self.k_trace = [(0.0, self.k)]
        while t < T:
            t_s = t / 1000.0
            in_probe = t < self.probe_until
            # --- 游戏产帧（被深度门挡住时，下一次尝试顺延）
            #     探针窗口里消费者清掉 backpressure 位 —— 生产端的 credit 与深度门都在
            #     df_present_credit_wait 里，标志位为 0 时整段 return（producer.cpp:5089），
            #     所以探针期间**不设深度上限**，否则测到的只是我们的排水速率。
            if not self.game_ready and t >= self.game_next:
                if in_probe or p.kd <= 0 or (self.pub - self.pres) < p.kd:
                    period = 1000.0 / self.f_true(t_s)
                    self.game_ready = True
                    ready_since = t
                    # 累加而不是 t+period：否则整数 ms 的取整会累积，把 55 fps 变成 52.6。
                    self.game_next += period
                    if self.game_next < t + 1.0:
                        self.game_next = t + period     # 长时间被挡之后重新对齐
                else:
                    self.game_next = t + 1.0
            # --- credit（探针窗口内放开）
            if in_probe:
                self.tokens = 1.0
            else:
                self.tokens = min(1.5, self.tokens + self.target_rate / 1000.0)
            # --- 发布
            if self.game_ready and (in_probe or self.tokens >= 1.0):
                if not in_probe:
                    self.tokens -= 1.0
                self.pub += 1
                q.append(t)
                self.last_pub_t = t
                if in_probe:
                    if self.probe_first_t is None:
                        self.probe_first_t = t
                    self.probe_last_t = t
                if not in_probe and ready_since is not None:
                    wait_ms = t - ready_since
                    self.wait_ema_ms = (wait_ms if self.wait_ema_ms <= 0 else
                                        self.wait_ema_ms - self.wait_ema_ms / 10.0 + wait_ms / 10.0)
                    self.pub_ring = (self.pub_ring + [(t, wait_ms)])[-8:]
                self.game_ready = False
                ready_since = None
            # --- 消费者 tick
            if t >= self.tick_next:
                vbn = self.vb_now(t)
                if q:
                    pub_t = q.pop(0)
                    self.pres += 1
                    hold = 1 if self.vb_prev is None else self.hold_bucket(vbn - self.vb_prev)
                    self.batches.append((t, self.k, hold))
                    self.vb_prev = vbn
                    self.lat.append(t - pub_t)
                    if self.last_acc_pub is not None:
                        self.ring = (self.ring + [max(1.0, pub_t - self.last_acc_pub)])[-p.median_n:]
                    self.ring_ts = (self.ring_ts + [pub_t])[-(p.median_n + 1):]
                    self.last_acc_pub = pub_t
                else:
                    self.gaps += 1
                # 累加（16.667 ms 的 tick 不能被取整成 17）；k 变了则重新锚定
                step = self.k * V
                cost = p.cons_a_ms + p.cons_b_ms * self.k
                if cost > step:
                    step = cost            # 消费者跟不上：tick 被拉长（输出自然掉）
                    self.cons_limited += 1
                if self.k != getattr(self, "tick_k", self.k):
                    self.tick_next = t + step
                    self.tick_k = self.k
                else:
                    self.tick_next += step
                    if self.tick_next < t + 1.0:
                        self.tick_next = t + step
            # --- 探针窗口闭合（A8 的接受规则）
            if self.probe_until > 0 and t >= self.probe_until:
                dt = t - self.probe_t0
                pubs = self.pub - self.probe_pub0
                self.probe_end_ms = self.probe_until
                self.probe_until = -1.0
                if (p.probe_est == "endpoint" and self.probe_first_t is not None and
                        self.probe_last_t is not None and
                        self.probe_last_t > self.probe_first_t):
                    f_meas = (pubs - 1) * 1000.0 / (self.probe_last_t - self.probe_first_t)
                else:
                    f_meas = (pubs * 1000.0 / dt) if dt > 0 else 0.0
                window_ok = (pubs >= 8 and 300.0 <= dt <= 500.0)
                accept = False
                if window_ok and f_meas > 1.0:
                    if self.probe_free <= 0.0:
                        accept = True
                    elif abs(f_meas - self.probe_free) <= p.probe_accept_pct * self.probe_free:
                        accept = True
                    elif self.probe_pend > 0.0 and \
                            abs(f_meas - self.probe_pend) <= p.probe_accept_pct * self.probe_pend:
                        accept = True
                    if not accept:
                        self.probe_pend = f_meas
                if accept:
                    self.probe_free = f_meas
                    self.probe_free_ms = t
                    self.probe_pend = 0.0
                    self.probe_samples.append(round(f_meas, 2))
            # --- 决策（每秒）
            if t - self.last_decision >= 1000.0:
                self.decide(t)
                if self.k_trace[-1][1] != self.k:
                    self.k_trace.append((t, self.k))
            # --- 探针启动（决策之后，与 C++ 同序）
            if self.measure == "perfect":
                self.probe_free = self.f_true(t_s)
                self.probe_free_ms = t
            elif self.probe_until < 0:
                due = (t - self.probe_free_ms) >= p.probe_period_ms
                fresh = (self.probe_free > 1.0 and
                         (t - self.probe_free_ms) < (p.probe_period_ms + p.probe_ttl_extra_ms))
                if due and (not fresh or (self.pub - self.pres) >= p.queue):
                    self.probe_until = t + p.probe_ms
                    self.probe_start_ms = t
                    self.probe_t0 = t
                    self.probe_pub0 = self.pub
                    self.probe_first_t = None
                    self.probe_last_t = None
            t += 1.0
        return self.result()

    # ------------------------------------------------------------ 结果
    def result(self):
        dur = self.T / 1000.0
        holds = {}
        for (_t, _k, h) in self.batches:
            holds[h] = holds.get(h, 0) + 1
        n = len(self.batches)
        slip = sum(1 for (_t, k, h) in self.batches if h != k)
        util = [(R_HZ / k) / self.f_true(bt / 1000.0) for (bt, k, _h) in self.batches]

        def k_at(t):
            kk = self.k_trace[0][1]
            for (tt, kv) in self.k_trace:
                if tt <= t:
                    kk = kv
                else:
                    break
            return kk

        wrong, samples = 0, 0
        for x in range(0, int(self.T), 100):
            f = self.f_true(x / 1000.0)
            opt = min(self.p.kmax, max(self.p.kmin, int(math.ceil(R_HZ / f))))
            samples += 1
            if k_at(float(x)) != opt:
                wrong += 1

        # 真值变化 >20% 之后，k 走到"理想档"用了多久
        lags, prev_f, step_t = [], self.f_true(0.0), None
        for x in range(100, int(self.T), 100):
            f = self.f_true(x / 1000.0)
            if abs(f - prev_f) > 0.2 * prev_f and step_t is None:
                step_t = x / 1000.0
            prev_f = f
            if step_t is not None:
                opt = min(self.p.kmax, max(self.p.kmin, int(math.ceil(R_HZ / f))))
                if k_at(x / 1000.0) == opt:
                    lags.append(round(x / 1000.0 - step_t, 1))
                    step_t = None
        return {
            "scenario": self.sc.get("note", ""),
            "measure": self.measure,
            "policy": dict(up=self.p.up, down=self.p.down, probe_period_ms=self.p.probe_period_ms,
                           beat=self.p.beat_max, beat_keep=self.p.beat_keep_extra,
                           fc=self.p.fc_mode, kd=self.p.kd, judge=self.p.use_judge),
            "duration_s": round(dur, 1),
            "batches": n,
            "content_fps": round(n / dur, 1),
            "true_fps_mean": round(sum(self.f_true(x / 100.0)
                                       for x in range(0, int(self.T), 100)) /
                                   max(1, int(self.T / 100)), 1),
            "hold": dict(sorted(holds.items())),
            "slip_per_s": round(slip / dur, 2),
            "gaps": self.gaps,
            "switches": self.switches,
            "switch_times": [round(x / 1000.0, 1) for x in self.switch_times[:16]],
            "reverts": self.reverts,
            "probes": len(self.probe_samples),
            "probe_samples": self.probe_samples,
            "lat_p50_ms": round(st.median(self.lat), 1) if self.lat else 0.0,
            "rate_util_p50": round(st.median(util), 3) if util else 0.0,
            "rate_util_min": round(min(util), 3) if util else 0.0,
            "wrong_k_pct": round(100.0 * wrong / max(1, samples), 1),
            "step_lag_s": lags,
        }


def fmt(r):
    pol = r["policy"]
    return ("%-34s %-7s beat=%2d fc=%-7s | content %5.1f (true %5.1f) util %.2f | "
            "hold %s | slip %.2f/s | sw %2d %s | wrongK %4.1f%% | lag %s | lat %.1f" %
            (r["scenario"][:34], r["measure"], pol["beat"], pol["fc"],
             r["content_fps"], r["true_fps_mean"], r["rate_util_p50"],
             ",".join("%dvb:%d" % (k, v) for k, v in r["hold"].items()),
             r["slip_per_s"], r["switches"], r["switch_times"][:6],
             r["wrong_k_pct"], r["step_lag_s"], r["lat_p50_ms"]))


def build(policy_name, **over):
    p = Policy(**over)
    if policy_name in ("fix_median3", "fix_all"):
        p.fc_mode = "median3"
    if policy_name in ("fix_beat_hyst", "fix_all"):
        p.beat_keep_extra = 3
    if policy_name in ("fix_band", "fix_all"):
        p.up, p.down = 0.95, 0.99
    if policy_name in ("fix_est", "fix_all"):
        p.probe_est, p.median_est = "endpoint", "span"
    return p


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--scenario", default="wave_slow")
    ap.add_argument("--list", action="store_true")
    ap.add_argument("--measure", default="real", choices=["real", "perfect"])
    ap.add_argument("--policy", default="current",
                    choices=["current", "fix_median3", "fix_beat_hyst", "fix_band", "fix_est", "fix_all"])
    ap.add_argument("--beat", type=int, default=None)
    ap.add_argument("--duration", type=float, default=0.0)
    ap.add_argument("--json", action="store_true")
    a = ap.parse_args()
    if a.list:
        for k, v in SCENARIOS.items():
            print("%-10s %s" % (k, v["note"]))
        return
    over = {}
    if a.beat is not None:
        over["beat_max"] = a.beat
    pol = build(a.policy, **over)
    dur = a.duration or (150.0 if a.scenario == "beat55" else 120.0)
    r = Sim(a.scenario, pol, measure=a.measure, duration_s=dur).run()
    print(json.dumps(r, indent=2) if a.json else fmt(r))


if __name__ == "__main__":
    main()
