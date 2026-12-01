#!/usr/bin/env python3
"""R16 控制律的可执行模型：与 `040_cadence.inc` / `160_main.inc` 同构。

为什么需要它：`df_pick_f_cap` 的算术可以抽真代码编译（T1），但**粘性 f_avail、
封档、epoch、影子区间**都活在时间轴上——它们在 1 s 决策拍之间才显出对错。真机一轮
50 分钟且波形不可重复，所以这里用确定性的植物模型把"症状"变成断言。

硬约束（TEST_PLAN §4.1）：`pick_f_cap` / `band_pick` / `band_apply` 必须与
`tests/df_cap/check_compile.py` 编译出的 C++ **逐例一致**——那边会把同一张用例表
分别喂给 C++ 和本文件，任何漂移都会立刻失败。
"""
from math import ceil, floor

R_DEFAULT = 120.0


def pick_f_cap(state, pframe_f, probe_fresh, probe_f, have_median, we_limit,
               f_est, capped_ticks, cap_hold, f_avail, gpu_cap):
    """逐行对应 040 的 df_pick_f_cap()。返回 (f, src)。"""
    f = 0.0
    src = 0
    if state == 0:
        return 0.0, 0
    if pframe_f > 1.0:
        f, src = pframe_f, 4
    elif probe_fresh and probe_f > 1.0 and state != 3:
        f, src = probe_f, 1
    elif have_median and not we_limit:
        f, src = f_est, 2
    if cap_hold and f_avail > 1.0 and f > f_avail * 1.02:
        f, src = f_avail, 5
    if cap_hold and capped_ticks >= 3 and f_est > 1.0 and f > f_est * 1.02:
        f, src = f_est, 5
    if f > 0.0 and gpu_cap > 1.0 and gpu_cap < f:
        f, src = gpu_cap, 3
    return f, src


def band_pick(kb, f_lo, f_hi, c_hz=R_DEFAULT):
    # v0.1.28（R26）：0.90/0.93（8%~10%）。"任何限帧器都给不出稳定的 60"，
    # 58.5-59.5 是常态，探针 ±1 Hz；±2% 的带把正常抖动判成换档。
    if kb * f_hi < c_hz * 0.90:
        return 2
    if kb > 2 and (kb - 1) * f_lo >= c_hz * 0.93:
        return 1
    return 0


def aimd_pick(k, content_hz, own_hz, c_eff=R_DEFAULT, panel_hz=R_DEFAULT, kmax=4,
              up_blocked=False, down_blocked=False, low_up=0.90, low_down=0.97):
    """与 040 的 df_aimd_pick 逐字同构（R39：用交付内容做迟滞）。"""
    k = max(2, min(k, kmax))
    if not (content_hz > 0.5):
        return (k, 0)
    if content_hz < low_up * c_eff:
        if k < kmax and not up_blocked:
            return (k + 1, 1)
        return (k, 0)
    if k > 2 and not down_blocked and content_hz >= low_down * panel_hz and own_hz > 1.0:
        if own_hz >= (1.03 * low_down * panel_hz) / (k - 1):
            return (k - 1, 2)
    return (k, 0)


def band_apply(kb, what, kmax):
    if what == 2 and kb + 1 <= kmax:
        return kb + 1
    if what == 1 and kb > 2:
        return kb - 1
    return kb


class Step:
    """与 160 的 DfStep 同构。"""
    __slots__ = ("out_at_fail", "until", "backoff_ms", "reason",
                 "seal_f_avail", "seal_ms")

    def __init__(self):
        self.out_at_fail = 0.0
        self.until = -1
        self.backoff_ms = 3000
        self.reason = 0
        self.seal_f_avail = 0.0
        self.seal_ms = -1

    def reset(self):
        self.__init__()


class Plant:
    """渲染卡 + 限帧器。input_rate(k) = min(capability, limiter, R/k)。"""

    def __init__(self, capability, limiter=0.0, c_hz=R_DEFAULT, half_rate=False,
                 dup_presents=False):
        self.capability = capability
        self.limiter = limiter          # 0 = 没有外部限帧
        self.c_hz = c_hz
        # v0.1.27（R25）：vsync 半速病态。k=2 的目标 60 正好等于面板刷新率，也就是
        # 游戏自己的 vsync 锁：任何扰动都会让它错过一个 vblank，而半速一旦站住就自稳
        # （30 整除 60）。T4 df_71 实测：I_game 由 16.7 变 33.2 ms 并保持 37 s。
        self.half_rate = half_rate
        # v0.1.28（R26）：presenter 用重复帧补满 vblank —— 真机实测 k=2 且输入 30 fps 时
        # DXGI PresentCount/SyncRefreshCount 仍是 1:1（120 presents/s，M5_hold2=40/窗）。
        # 所以"presents"不能当内容速率。
        self.dup_presents = dup_presents

    def free_rate(self):
        return min(self.capability, self.limiter) if self.limiter > 0 else self.capability

    def _half(self, k):
        """k=2 且目标几乎等于自由速率 -> 掉进 vsync 半速。"""
        if not self.half_rate or k != 2:
            return False
        return (self.c_hz / k) >= 0.97 * self.free_rate() - 1e-9

    def input_rate(self, k):
        target = self.c_hz / k
        cap = self.capability
        if self.limiter > 0:
            cap = min(cap, self.limiter)
        if self._half(k):
            return min(cap, target) * 0.5
        return min(cap, target)

    def out(self, k):
        return k * self.input_rate(k)

    def presents(self, k):
        """面板 presents（DXGI 口径）。dup_presents 时会被补满到 c_hz。"""
        if self.dup_presents and self.out(k) < self.c_hz - 1e-9:
            return self.c_hz
        return self.out(k)

    def wait_share(self, k):
        # 我们的 credit 目标低于"没人拦能跑到"的速率 -> 游戏在等我们
        if self._half(k):
            return 0.70          # 半速时它每帧都在等 credit（真机 0.66-0.72）
        return 0.45 if (self.c_hz / k) < self.free_rate() - 1e-9 else 0.05


class Controller:
    """一次 tick = C4 决策拍（1 s）。只实现 R16 涉及的路径。"""

    def __init__(self, cap_hold=True, cap_band=0, c_hz=R_DEFAULT, kmax=4,
                 allow_1x=False, probe_ttl_ms=45000, underfill_monitor=True,
                 under_confirm=2, probe_avg=1):
        self.probe_ttl_ms = probe_ttl_ms
        self.underfill_monitor = underfill_monitor
        self.under_confirm = under_confirm
        self.under_ticks = 0
        # v0.1.21（R18）：探针值取最近 N 次的**中位数**。350 ms 窗口的量化步长是
        # 2.86 Hz（DATA_RATE 实测），比死区（0.6 Hz）宽 4 倍；单次探针在边界上是
        # 掷硬币。N=1 表示旧行为。
        self.probe_avg = probe_avg
        self.c_hz = c_hz
        self.kmax = kmax
        self.cap_hold = cap_hold
        self.cap_band = cap_band          # 0 off / 1 shadow / 2 on
        self.allow_1x = allow_1x
        self.last_k = 0
        self.warm = 0
        self.dwell_until = -1
        self.state = 0
        self.capped_ticks = 0
        self.f_avail = 0.0
        self.f_avail_t = None
        self.steps = [Step() for _ in range(8)]
        self.pending = None
        self.revert_to = None
        self.switches = 0
        self.events = []                  # (kind, payload)
        self.f_cap = 0.0
        self.f_src = 0
        self.f_lo = 0.0
        self.f_hi = 0.0
        self.would = 0
        self.trial_result = 0
        self.epoch = 0
        # v0.1.27（R25）：k=2 的"边界塌陷"封印与一次性日志标记。
        self.seal2_until = None
        self.halfrate_told = 0
        self.halfrate_n = 0

    # ---- 事件（与 events.jsonl 的 kind 同名） ----
    def _emit(self, kind, **kw):
        self.events.append((kind, kw))

    def reset(self, now):
        """epoch：producer 重启/重连。对应 160 的 P2 清零块。"""
        self.epoch += 1
        self.last_k = 0
        self.warm = 0
        self.dwell_until = -1
        self.capped_ticks = 0
        self.f_avail = 0.0
        self.f_avail_t = None
        self.steps = [Step() for _ in range(8)]
        self.pending = None
        self.revert_to = None
        self.f_cap = 0.0
        self.f_src = 0
        self.f_lo = self.f_hi = 0.0
        self.would = 0
        self.trial_result = 0
        self.state = 0
        # v0.1.27（R25）：新纪元里"60 站不住"的结论作废。
        self.seal2_until = None
        self.halfrate_told = 0
        self.halfrate_n = 0

    # ---- 裁决（C++ 的 df_judge_tick，1.5 s 窗口） ----
    def _judge(self, now, plant, out_after=None):
        p = self.pending
        if p is None or now < p["end"]:
            return
        if out_after is None and plant is not None:
            # 裁决看**面板 presents**（DXGI 口径），与 C++ 一致：presenter 会重复补满，
            # 所以 presents=120 并不代表内容 120 —— 那由监视器的内容速率兜底。
            out_after = plant.presents(p["to"]) if hasattr(plant, "presents")                 else plant.out(p["to"])
        out_before = p["out_before"]
        # C++：输出数据没到（DXGI stats 冻结/窗口不足）时延长一次，最多 4 s，然后中止。
        if out_before < 0.0 or out_after is None:
            if now - p["start"] < 4000:
                p["end"] = now + 1000
                return
            self.pending = None
            self.trial_result = 3
            self._emit("trial", t=now, frm=p["from"], to=p["to"], result=3,
                       out_after=-1.0, f_avail=0.0)
            return
        self.pending = None
        err_before = max(0.0, self.c_hz - out_before)
        err_after = max(0.0, self.c_hz - out_after)
        is_up = p["to"] > p["from"]
        if is_up:
            earned = (err_before <= 0.02 * self.c_hz or
                      (out_after - out_before) >= 0.30 * err_before)
        else:
            # R26：10%（58.5-59.5 是限帧器的常态，4% 会把每次 k=2 都判失败）
            earned = err_after <= max(0.10 * self.c_hz, err_before * 0.93)
        if earned:
            self.steps[p["to"] & 7].reset()
            if p["to"] < p["from"]:          # 降档兑现 -> 旧的能力上限被推翻
                self.f_avail = 0.0
                self.f_avail_t = None
            self.trial_result = 1
            self._emit("trial", t=now, frm=p["from"], to=p["to"], result=1,
                       out_after=out_after, f_avail=0.0)
            return
        reason = 1 if is_up else 2           # 1 超调 / 2 欠供
        f_avail_trial = (out_after / p["to"]) if out_after > 1.0 else 0.0
        # v0.1.27（R25）：target 60 的降档试验掉到严格一半 -> vsync 半速病态（见 C++）。
        if (not is_up) and p["to"] == 2 and out_after > 1.0 and \
                out_after < 0.70 * self.c_hz:
            f_avail_trial = 0.88 * (self.c_hz * 0.5)
            self.halfrate_n = min(4, self.halfrate_n + 1)
            self.seal2_until = now + min(600000, 180000 * self.halfrate_n)
            if not self.halfrate_told:
                self.halfrate_told = 1
                self._emit("half_rate", t=now, out_after=out_after, f_est=0.0,
                           seal_ms=180000, f_avail=f_avail_trial)
        st = self.steps[p["to"] & 7]
        st.out_at_fail = out_after
        st.reason = reason
        st.seal_f_avail = f_avail_trial if reason == 2 else 0.0
        st.seal_ms = now
        st.until = now + st.backoff_ms
        if st.backoff_ms < 60000:
            st.backoff_ms *= 2
        self.revert_to = p["from"]
        if reason == 2 and f_avail_trial > 1.0:
            self.f_avail = f_avail_trial
            self.f_avail_t = now
            self.trial_result = 2
            self._emit("trial", t=now, frm=p["from"], to=p["to"], result=2,
                       out_after=out_after, f_avail=f_avail_trial)
        else:
            self.trial_result = 3
            self._emit("trial", t=now, frm=p["from"], to=p["to"], result=3,
                       out_after=out_after, f_avail=f_avail_trial)

    # ---- 一个决策拍 ----
    def tick(self, now, cur, plant, probes, measured=None):
        probe_t, probe_val = probes[-1] if probes else (None, 0.0)
        prev_probe_val = probes[-2][1] if len(probes) >= 2 else 0.0
        # v0.1.24（R22）：决策值 = min(最新, 最近 3 次中位数)。350 ms 探针在 58.8
        # 这条 k=2 门槛上会 ±1 Hz 抖（T4 df_71），单次样本会驱动 2<->3。
        # 升档要保守（min），降档要快（最新值低时立刻生效）。
        probe_dec = probe_val
        if probes:
            recent = sorted(v for _t, v in probes[-3:])
            med = recent[len(recent) // 2] if len(recent) >= 3 else recent[0]
            probe_dec = min(probe_val, med)
        probe_fresh = (probe_t is not None and
                       (now - probe_t) < self.probe_ttl_ms)
        m = measured or {}
        self._judge(now, plant, m.get("out_after"))   # C++：在 warm/dwell 之前

        # C++ 的顺序：warm / dwell 直接 return（不累计 capped / 欠供拍）。
        if self.warm < 3:                    # consumer warm-up
            self.warm += 1
            return cur
        if now < self.dwell_until:           # 换档后 3 s 不重评
            return cur

        if measured is not None:
            # 物理循环（tests/df_cap/physical.py）：用**实测**的 f_est / waitShare / out，
            # 而不是理想植物。out_now < 0 表示 DXGI 这窗口没有数据。
            f_est = m.get("f_est", 0.0)
            wait = m.get("wait", -1.0)
            out_now = m.get("out_now", -1.0)
        else:
            f_est = plant.input_rate(cur)
            wait = plant.wait_share(cur)
            out_now = plant.presents(cur)   # R26：面板口径（会被重复帧补满）

        # ---- v3 §4 四态状态机（0.15 / 0.10 非对称）----
        have_rate = f_est > 1.0
        have_probe = probe_fresh and probe_val > 1.0
        target = self.c_hz / max(2, cur)
        limiting = wait > (0.10 if self.state == 2 else 0.15)
        if not have_rate and not have_probe:
            st = 0
        elif limiting:
            st = 2
        elif have_rate and not have_probe and wait < 0.15 and f_est < 0.95 * target:
            st = 3
        else:
            st = 1
        self.state = st

        # 与 R17 的欠供监测同一套归因门：消费卡忙 / 单帧成本超 vblank 时，输入低是
        # **我们这边**的问题，不能记成游戏能力不足。
        capped_now = (0.0 <= wait < 0.15 and f_est > 1.0 and
                      f_est < 0.95 * target and
                      m.get("consumer_ok", True) and m.get("cost_ok", True))
        self.capped_ticks = self.capped_ticks + 1 if capped_now else 0

        # ---- 可达证据的维护（P0/P3）----
        if self.f_avail_t is not None and now - self.f_avail_t > 120000:
            self.f_avail = 0.0
            self.f_avail_t = None
        if self.cap_hold and self.capped_ticks >= 3 and f_est > 1.0:
            self.f_avail = f_est
            self.f_avail_t = now
            self.trial_result = 0
        # v0.1.28（R26）：探针 >= 1.08 x (c/2) -> 半速的物理前提没了 -> 解封。
        if (self.seal2_until is not None and probe_fresh and probe_val > 1.0 and
                probe_val >= 1.08 * (self.c_hz * 0.5)):
            self.seal2_until = None
            self.halfrate_n = 0
        if (probe_fresh and self.f_avail > 1.0 and probe_t is not None and
                (self.f_avail_t is None or probe_t > self.f_avail_t) and
                probe_val > self.f_avail * 1.05 and
                prev_probe_val > self.f_avail * 1.05):
            self.f_avail = 0.0
            self.f_avail_t = None

        # v0.1.20（R17）：稳态欠供监测。裁决只在换档后 1.5 s 看一次；之后如果能力
        # 掉下去，k 会一直停在"每 vblank 差一点"的状态（真机上是 ~4 fps 的 beat）。
        # 连续 3 拍 out < 0.98R 且我们没在限流 -> 把实测输入率记为可达证据。
        if self.underfill_monitor:
            # v0.1.27（R25）：`wait < 0.15` 不是必要条件 —— k=2 时游戏掉到 30 fps
            # （vsync 半速）每帧都在等 credit（wait≈0.7），旧判据把它当成"我们在限流"，
            # 于是 50% 的输出持续 37 s 没人发现（T4 df_71）。"输入远低于我们请求的
            # 速率"本身就是不合格证据，无论谁在等谁。
            starving = f_est > 1.0 and f_est < 0.85 * target
            # R28：扣掉我们自己的等待，才是游戏自己的速率。
            free_hz = (f_est / max(0.25, 1.0 - max(0.0, wait))) if f_est > 1.0 else 0.0
            game_short = free_hz > 1.0 and free_hz < 0.90 * target
            if (out_eff := (f_est * cur if f_est > 1.0 else -1.0)) > 1.0 and \
                    out_eff < 0.90 * self.c_hz and free_hz >= 1.20 * target and wait > 0.30:
                if not getattr(self, "lock_told", False):
                    self.lock_told = True
                    self._emit("pacer_lock", t=now, free=free_hz, wait=wait)
            # v0.1.28（R26）：**内容速率** k*f。真机上 k=2 + 输入 30 fps 时 presenter 仍然
            # 每秒 present 120 张（同一张重复两次），presents 口径恒等于 120 -> 旧判据
            # 永远不成立（30x2 跑 37 s、K_underfill=0）。
            out_eff = f_est * cur if f_est > 1.0 else -1.0
            under = (((out_eff > 1.0 and out_eff < 0.90 * self.c_hz) or
                      (out_now >= 0.0 and out_now < 0.90 * self.c_hz)) and
                     0.0 <= wait and game_short and f_est > 1.0 and
                     m.get("consumer_ok", True) and m.get("cost_ok", True) and
                     not m.get("probe_disturbed", False))
            self.under_ticks = self.under_ticks + 1 if under else 0
            if self.under_ticks >= self.under_confirm:
                ev = f_est
                # v0.1.27（R25）：k=2 的边界塌陷 —— 30 是病态不是能力（按 30 算会得 k=4）。
                if cur == 2:
                    half = self.c_hz * 0.5
                    # R27：半速是**严格的一半**（target/2 ±15%）；35 fps 那种大幅掉档
                    # 不是病态，应该按实测率去加 k。
                    if f_est > 1.0 and (0.425 * target) <= f_est <= (0.575 * target):
                        ev = 0.88 * half
                        self.halfrate_n = min(4, self.halfrate_n + 1)
                        self.seal2_until = now + min(600000, 180000 * self.halfrate_n)
                        if not self.halfrate_told:
                            self.halfrate_told = 1
                            self._emit("half_rate", t=now, f_est=f_est,
                                       seal_ms=180000, f_avail=ev)
                self.f_avail = ev
                self.f_avail_t = now

        f_cap, src = pick_f_cap(self.state, 0.0, probe_fresh, probe_dec,
                                f_est > 1.0, self.state == 2, f_est,
                                self.capped_ticks, self.cap_hold,
                                self.f_avail, 0.0)
        # v0.1.29（R27）：欠供监测的输出证据无条件生效（cap_hold 只关 probe 的粘性）。
        if (self.under_ticks >= self.under_confirm and self.f_avail > 1.0 and
                f_cap > self.f_avail * 1.02):
            f_cap, src = self.f_avail, 5
        self.f_cap, self.f_src = f_cap, src

        k_new, k_band, k_closed = cur, cur, cur
        if f_cap > 1.0:
            k_closed = max(1, int(ceil(self.c_hz / f_cap)))
            # 能力区间（P4）：加 k 用乐观值，减 k 用悲观值
            lo = hi = 0.0
            if self.f_avail > 1.0:
                hi = min(hi, self.f_avail) if hi > 0 else self.f_avail
                lo = max(lo, self.f_avail * 0.98)
            if probe_fresh and probe_dec > 1.0:
                lo = max(lo, probe_dec * 0.98)
                p_hi = probe_dec * 1.02
                hi = min(hi, p_hi) if hi > 0 else p_hi
            if src == 5 and f_cap > 1.0:
                lo = hi = f_cap
            if hi <= 0:
                hi = f_cap
            if lo <= 0:
                lo = f_cap
            if lo > hi:
                lo = hi
            self.f_lo, self.f_hi = lo, hi

            kb = min(max(cur, 2), self.kmax)
            k_pt = band_pick(kb, f_cap, f_cap, self.c_hz)
            if self.cap_band == 0:
                k_new = band_apply(kb, k_pt, self.kmax)
                self.would = 0
            else:
                k_rb = band_pick(kb, lo if lo > 1.0 else f_cap,
                                 hi if hi > 1.0 else f_cap, self.c_hz)
                self.would = k_rb
                if self.cap_band == 2:
                    k_new = band_apply(kb, k_rb, self.kmax)
                else:
                    k_new = band_apply(kb, k_pt, self.kmax)
                    if k_rb != k_pt:
                        self._emit("cap_band", t=now, would=k_rb, applied=k_pt,
                                   f_lo=lo, f_hi=hi)
            if k_closed <= 1:
                k_new = k_closed
            # v0.1.22（R20）：消费卡的两道物理闸门（与 C++ 的 A18b / A11 同构）。
            #   A18b：升 k（降低输入率）会把 b 放大到 b·k_new/kb；>95% 就拒绝升档。
            #   A11：一个输出就超过一个 vblank 时，没有任何 k 能填满面板 -> 保持 cur。
            if measured is not None:
                busy = m.get("consumer_busy", 0.0)
                if k_new > kb and busy > 0.0 and (busy * k_new / kb) > 0.95:
                    k_new = kb
            k_band = k_new
            if measured is not None:
                own = m.get("own_cost_ms", 0.0)
                if own > 0.0 and k_new >= 2 and (own / k_new) > (1000.0 / self.c_hz):
                    k_new = cur

        if k_new < 2 and not self.allow_1x:
            k_new = 2
        k_new = min(k_new, self.kmax)
        # v0.1.27（R25）：k=2 的边界塌陷封印。约束（不是速率决策）-> 把 k_band 清掉，
        # 否则它会被登记成一次"假设"并进入裁决/回滚。
        if self.seal2_until is not None and now >= self.seal2_until:
            self.seal2_until = None
        if self.seal2_until is not None and k_new < 3:
            k_new = 3
            k_band = 0

        # ---- 失败记忆（A5 + R16 的欠供封档）----
        if k_new != cur:
            stp = self.steps[k_new & 7]
            blocked = False
            if stp.out_at_fail > 0.0:
                if stp.reason == 2:
                    evidence = (probe_fresh and probe_t is not None and
                                stp.seal_ms is not None and probe_t > stp.seal_ms and
                                probe_val > stp.seal_f_avail * 1.05 and
                                prev_probe_val > stp.seal_f_avail * 1.05) or \
                               (now >= stp.until + 120000)
                    blocked = not evidence
                else:
                    blocked = (now < stp.until and
                               out_now < stp.out_at_fail * 1.08)
            if blocked:
                self._emit("blocked", k=k_new, reason=stp.reason)
                k_new = cur

        # ---- 回滚（judge 设置，本拍生效；登记会看到它）----
        is_revert = False
        if self.revert_to is not None:
            k_new = self.revert_to
            self.revert_to = None
            is_revert = True
            self.dwell_until = now + 1000

        return self._registration(now, cur, k_new, k_band, k_closed,
                                  f_est, wait, out_now, is_revert, f_cap, src)

    def _registration(self, now, cur, k_new, k_band, k_closed, f_est, wait,
                      out_now, is_revert, f_cap=None, src=None):
        f_cap = self.f_cap if f_cap is None else f_cap
        src = self.f_src if src is None else src
        if k_new != cur or self.last_k == 0:
            self.last_k = k_new
            if k_new != cur:
                self.switches += 1
                self.dwell_until = now + 3000
                rate_decision = (k_band == k_new) and (k_closed > 1)
                if not is_revert and rate_decision and self.state != 3:
                    self.pending = {"from": cur, "to": k_new, "start": now,
                                    "end": now + 1500,
                                    "target": self.c_hz / k_new,
                                    "out_before": out_now}
                else:
                    self.pending = None
                    self._emit("not_adjudicated", k=k_new, revert=is_revert)
                self._emit("k_switch", t=now, frm=cur, to=k_new, f_cap=f_cap, src=src,
                           state=self.state, f_est=f_est, wait=wait,
                           bound_by=("judge_revert" if is_revert else "capability"))
        return k_new


def run(scn, duration_s=180, tick_ms=1000):
    """跑一个场景。scn 字段见 check.py 的 S1–S11。"""
    ctl = Controller(cap_hold=scn.get("cap_hold", True),
                     cap_band=scn.get("cap_band", 0),
                     allow_1x=scn.get("allow_1x", False),
                     probe_ttl_ms=scn.get("probe_period_ms", 30000) + 15000)
    plant = Plant(scn["capability"], scn.get("limiter", 0.0),
                  half_rate=scn.get("half_rate", False),
                  dup_presents=scn.get("dup_presents", False))
    probes = list(scn.get("probes", []))
    period = scn.get("probe_period_ms", 30000)
    next_probe = scn.get("first_probe_ms", 0)
    k = scn.get("start_k", 3)
    trace = []
    t = 0
    while t < duration_s * 1000:
        for at, lim in scn.get("limiter_at", []):
            if t == at:
                plant.limiter = lim
        for at, cap in scn.get("capability_at", []):
            if t == at:
                plant.capability = cap
        # 真实波动场景：直接复用 tests/df_sandbox/sim.py 的 SCENARIOS["..."]["f"]
        cap_fn = scn.get("capability_fn")
        if cap_fn is not None:
            plant.capability = cap_fn(t / 1000.0)
        if scn.get("probe", True) and t >= next_probe:
            if k == 2 and scn.get("probe_skip_k2", True):
                # v0.1.27（R25）：k=2 不探针。目标 60 = 面板刷新率 = 游戏自己的 vsync
                # 锁，放开 350 ms 会把它打进 30 fps 半速并自稳（T4 df_71 实测）。
                # "还能不能稳住 60"由输出侧的稳态欠供监测回答（2 拍、零扰动）。
                next_probe = t + period
            else:
                val = scn["probe_fixed"] if "probe_fixed" in scn else plant.free_rate()
                if scn.get("probe_quant"):
                    # 350 ms 窗口 + 整数发布数 -> 2.86 Hz 的量化步长（DATA_RATE 实测）
                    val = round(max(1.0, val * 0.35)) / 0.35
                # 偶发污染：每 N 次探针有一次报高 X%（真机上见过"释放窗口赶上轻负载"）
                oe = scn.get("probe_outlier_every", 0)
                if oe and len(probes) and (len(probes) % oe) == 0:
                    val *= scn.get("probe_outlier_factor", 1.2)
                probes.append((t, val))
                next_probe = t + period
        if t in scn.get("epoch_at", []):
            ctl.reset(t)
        k = ctl.tick(t, k, plant, probes)
        trace.append({"t": t, "k": k, "f_cap": ctl.f_cap, "src": ctl.f_src,
                      "f_avail": ctl.f_avail, "state": ctl.state,
                      "out": plant.out(k)})
        t += tick_ms
    return ctl, trace
