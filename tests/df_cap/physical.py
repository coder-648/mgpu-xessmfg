#!/usr/bin/env python3
"""P0：把 R16–R18 的决策核心放进 `df_sandbox` 的**物理闭环**里。

`df_cap/sim.py` 的 Controller 是策略层（与 040/160 原文逐例对齐），但它的植物是理想化的
（没有 credit/深度门/vblank/探针窗口）。`df_sandbox/sim.py` 有真实的物理层，却只驱动旧
Policy。这里把两者接起来：

    df_sandbox.Sim 的产帧 / token bucket / 深度门 / 固定 tick / vblank / 350 ms 探针窗口
        -> 每拍把**实测**的 f_est / waitShare / out_hz 交给 df_cap.sim.Controller
        -> Controller 返回新的 k，写回物理层

这样 R16–R18 的阈值（2 拍、0.98R、5%、120 s）就有了物理单位。附加建模：
  * 切档代价 `switch_cost_ms`（默认 500 ms）：只做计量，不动物理层；
  * 决策迟到 `drop_every`：每隔 N 次决策跳过一拍（模拟 tick 被拖慢）。
"""
import importlib.util
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
sys.path.insert(0, HERE)
import sim as _model  # noqa: E402

_spec = importlib.util.spec_from_file_location(
    "df_sandbox_sim", os.path.join(ROOT, "tests", "df_sandbox", "sim.py"))
_sb = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(_sb)

R_HZ = _sb.R_HZ


class R16Sim(_sb.Sim):
    """物理闭环 + R16–R18 控制器。"""

    def __init__(self, scenario, duration_s=120.0, probe_period_ms=8000,
                 switch_cost_ms=500.0, drop_every=0, measure="real",
                 cons_a_ms=0.0, cons_b_ms=0.0, start_k=2, **ctl_kw):
        pol = _sb.Policy(probe_period_ms=probe_period_ms, probe_ms=350,
                         probe_est="endpoint", median_est="span", median_n=16,
                         kd=2, queue=1, cons_a_ms=cons_a_ms, cons_b_ms=cons_b_ms)
        super().__init__(scenario, pol, measure=measure, duration_s=duration_s)
        self.k = start_k
        self.target_rate = R_HZ / self.k
        self.ctl = _model.Controller(probe_ttl_ms=probe_period_ms + 15000, **ctl_kw)
        self.switch_cost_ms = switch_cost_ms
        self.disturbed_ms = 0.0
        self.drop_every = drop_every
        self.decisions = 0
        self.executed = 0
        self.trials = []
        self._ev_cursor = 0
        self._probe_hist = []          # 被接受探针的历史 (t_ms, value)
        self._dist_applied = False

    # ---- 实测输入（与 C++ 里 df_control_tick 的口径一致） ----
    def _f_est(self):
        n = len(self.ring_ts)
        if n >= 5:
            span = self.ring_ts[-1] - self.ring_ts[0]
            return (n - 1) * 1000.0 / span if span > 0 else 0.0
        return 0.0

    def _out_now(self, t):
        v = self.out_hz(t - 1000.0, t, self.k)
        return v if v > 1.0 else -1.0          # -1 = 这窗口没有数据（DXGI 冻结）

    def decide(self, t):
        self.last_decision = t
        self.decisions += 1
        if self.drop_every and (self.decisions % self.drop_every) == 0:
            return                              # 决策迟到：这一拍被跳过
        self.executed += 1

        f_est = self._f_est()
        wait = (self.wait_ema_ms * 1e-3 * f_est) if f_est > 1.0 else -1.0
        out_now = self._out_now(t)
        if self.probe_free > 1.0 and (
                not self._probe_hist or
                self._probe_hist[-1][0] != self.probe_free_ms):
            self._probe_hist.append((self.probe_free_ms, self.probe_free))
        probes = self._probe_hist[-4:]
        # 消费卡：每批 k 张的真实成本（与 A18b/A11 同一口径）
        cost = self.p.cons_a_ms + self.p.cons_b_ms * self.k
        step = max(self.k * self.V, cost)
        measured = {
            "f_est": f_est,
            "wait": wait,
            "out_now": out_now,
            "own_cost_ms": cost,
            "consumer_busy": (cost / step) if step > 0 else 0.0,
            "consumer_ok": (self.k < 2) or (cost / self.k) < self.V,
            "cost_ok": (self.k < 2) or (cost / self.k) < self.V,
            # 探针窗口（及之后 1 s）的输出被我们故意扰动过。
            # 与 C++ 的 `now < g_df_probe_until_ms + 1000` 对齐：窗口**期间**也算。
            "probe_disturbed": (self.probe_until > 0 or
                                (t - self.probe_end_ms) < 1000.0),
        }
        p = self.ctl.pending
        if p is not None and t >= p["end"]:
            v = self.out_hz(p["start"], t, p["to"])
            measured["out_after"] = v if v > 1.0 else None

        k_new = self.ctl.tick(t, self.k, None, probes, measured)
        if k_new != self.k:
            self.switches += 1
            self.switch_times.append(t)
            self.disturbed_ms += self.switch_cost_ms
            self.k = k_new
            self.target_rate = R_HZ / self.k

        # 记录试验（用于断言兑现/回滚）
        for kind, ev in self.ctl.events[self._ev_cursor:]:
            if kind == "trial":
                self.trials.append(ev)
        self._ev_cursor = len(self.ctl.events)

    # ---- P0：切档代价（把 0.5 s 内的批次打散） ----
    def _apply_switch_disturbance(self):
        if self._dist_applied or not self.switch_times or self.switch_cost_ms <= 0:
            return
        self._dist_applied = True
        out = []
        j = 0
        for (bt, k, hold) in self.batches:
            hit = any(ts <= bt < ts + self.switch_cost_ms for ts in self.switch_times)
            if hit:
                hold = (k - 1) if (j % 2 == 0) else (k + 1)
                hold = max(1, min(6, hold))
                j += 1
            out.append((bt, k, hold))
        self.batches = out
        self.disturbed_batches = j

    def _first_clean_ms(self):
        """切档后第一批"连续 3 批都在 k 桶里"的时间（df_switch 的 first_clean）。"""
        res = []
        b = self.batches
        for ts in self.switch_times:
            for i in range(len(b)):
                bt, k, h = b[i]
                if bt <= ts:
                    continue
                if (h == k and i + 2 < len(b) and
                        b[i + 1][2] == b[i + 1][1] and b[i + 2][2] == b[i + 2][1]):
                    res.append(bt - ts)
                    break
        return res

    # ---- 物理层结果 ----
    def physical_result(self):
        self._apply_switch_disturbance()
        r = self.result()
        fc = self._first_clean_ms()
        dur = self.T / 1000.0
        under = 0
        samples = 0
        for x in range(1000, int(self.T), 1000):
            k = self.k_trace[0][1]
            for (tt, kv) in self.k_trace:
                if tt <= x:
                    k = kv
            out = self.out_hz(x - 1000.0, float(x), k)
            if 0.0 < out < 0.98 * R_HZ:
                under += 1
            samples += 1
        r.update({
            "physical": True,
            "disturbed_s": round(self.disturbed_ms / 1000.0, 2),
            "disturbed_pct": round(100.0 * self.disturbed_ms / (dur * 1000.0), 2),
            "disturbed_batches": getattr(self, "disturbed_batches", 0),
            "first_clean_ms": (sorted(fc)[len(fc) // 2] if fc else 0.0),
            "cons_limited": self.cons_limited,
            "underfill_pct": round(100.0 * under / max(1, samples), 2),
            "decisions": self.decisions,
            "executed": self.executed,
            "trials": self.trials,
            "k_final": self.k,
        })
        return r


def run_physical(scenario, duration_s=120.0, probe_period_ms=8000, **kw):
    s = R16Sim(scenario, duration_s=duration_s, probe_period_ms=probe_period_ms, **kw)
    s.run()
    return s, s.physical_result()
