#!/usr/bin/env python3
"""画质阶梯（v3 约束 ⑤）的自检：L2 的两个真机缺陷必须不再出现。

为什么用仿真：L2 是**状态机**（运动 dwell + 进/出锁），真机数据只能说明"这一轮
碰到没有"，说明不了"阈值附近抖起来会怎样"。Q2（`df_45`，180 s / 45 次
SetEnabled）正是阈值抖动，这里把它的形状固化成断言。

两条规则（`160_main.inc` 的约束 ⑤，v0.1.18 / R15）：

  缺陷 ①   `--df-allow-1x` 没开时 L2 没有合法终点（k=1 会被夹回 2）
            -> 整条阶梯跳过，k 保持速率决策的结果，并打一次
               `df ladder: skipped (1x not allowed)`
  缺陷 ②   L2 的进入/退出都要有驻留：
               进入  连续 >=1 s 快速运动，且距上次变化 >=3 s
               退出  连续 >=3 s 不再是快速运动，且之后 3 s 不许重进

仿真与 C++ 逐字同构（决策拍 1 s；k 变化后 3 s dwell 内不决策；末尾的
`k<2 && !allow_1x -> 2` 夹取也保留），所以这里的断言可以直接读成"控制器会怎样"。
"""
import os
import random
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
SRC = os.path.join(ROOT, "dynamic_frame", "modules", "160_main.inc")

checks = 0
fails = 0


def check(cond, msg):
    global checks, fails
    checks += 1
    if not cond:
        fails += 1
    print("[ %s ] %s" % ("ok" if cond else "FAIL", msg))
    return cond


class Ladder:
    """与 160_main.inc 约束 ⑤ 同构的状态机（一次调用 = 一个决策拍）。"""

    def __init__(self):
        self.active = False
        self.lock_until = 0
        self.fast_since = 0
        self.slow_since = 0
        self.told = 0            # 0 无 / 1 L1 / 2 L2 / 3 跳过
        self.logs = []

    def log(self, what):
        self.logs.append(what)

    def decision(self, now_ms, k_rate, allow_1x, fast_motion, f_below_q=True):
        k = k_rate
        if not f_below_q:
            self.active = False
            self.fast_since = 0
            self.slow_since = 0
            self.told = 0
            return k
        if fast_motion:
            if self.fast_since == 0:
                self.fast_since = now_ms
            self.slow_since = 0
        else:
            if self.slow_since == 0:
                self.slow_since = now_ms
            self.fast_since = 0

        if not allow_1x:
            self.active = False
            if self.told != 3:
                self.told = 3
                self.log("skipped")
        elif not self.active:
            if (fast_motion and self.fast_since != 0 and
                    now_ms - self.fast_since >= 1000 and now_ms >= self.lock_until):
                self.active = True
                self.lock_until = now_ms + 3000
                self.told = 2
                self.log("L2")
        elif (not fast_motion and self.slow_since != 0 and
              now_ms - self.slow_since >= 3000 and now_ms >= self.lock_until):
            self.active = False
            self.lock_until = now_ms + 3000
            self.told = 1
            self.log("L2_exit")

        if self.active:
            k = 1
        elif not fast_motion and self.told not in (1, 3):
            self.told = 1
            self.log("L1")
        return k


def sim(motion, allow_1x=True, duration_s=180, k_rate=3, f_below_q=True, sec3_dwell=True):
    """跑一段运动序列。返回换档次数、事件与 k=1 的时间占比。

    motion(t_ms) -> bool（快速运动）。sec3_dwell=True 时，k 变化后 3 s 内不决策
    （`dwell_until`，也是真机 Q2 的值）。
    """
    lad = Ladder()
    k = k_rate
    blocked = 0
    changes = 0
    ones = 0
    ticks = 0
    t = 0
    dur_ms = duration_s * 1000
    while t < dur_ms:
        if not (sec3_dwell and t < blocked):
            new = lad.decision(t, k_rate, allow_1x, motion(t), f_below_q)
            if new != k:
                changes += 1
                blocked = t + 3000
            # 真机末尾的夹取（防御线，不是决策的一部分）
            if new < 2 and not allow_1x:
                new = 2
            k = new
            ticks += 1
            ones += 1 if k == 1 else 0
        t += 1000
    return {"changes": changes, "events": [e for e in lad.logs],
            "k": k, "one_share": ones / ticks if ticks else 0.0}


src = open(SRC, encoding="utf-8", errors="ignore").read()

print("== A. 源码里有这两条修复（防止注释/代码脱节） ==")
check("df ladder: skipped (1x not allowed)" in src,
      "缺陷 ①：`ladder: skipped (1x not allowed)` 在源码里")
check("s_l2_fast_since != 0 &&" in src and ">= 1000" in src,
      "缺陷 ②：进入前要求连续 >=1 s 快速运动（s_l2_fast_since / 1000）")
check("s_l2_slow_since != 0 &&" in src and ">= 3000" in src,
      "缺陷 ②：退出前要求连续 >=3 s 不再快速（s_l2_slow_since / 3000）")
check(src.count("s_l2_lock_until = now_ms + 3000;") >= 2,
      "进/出各锁 3 s（两处 s_l2_lock_until）")
check(re.search(r"if \(k < 2 && !g_df_allow_1x\) \{ k = 2; \}", src) is not None,
      "夹取仍然存在（作为最后一道防御，而不再承担 L2 的语义）")
check("static bool      s_l2_active" in src, "L2 有独立状态（不是每次重算）")

print("== B. 没开 --df-allow-1x：阶梯整条跳过，k 不降 ==")
r = sim(lambda t: True, allow_1x=False)
check(r["k"] == 3, "60 s 持续快速运动 -> k=%d（保持 3，不变成 2）" % r["k"])
check(r["changes"] == 0, "换档 %d 次（应为 0）" % r["changes"])
check(r["events"] == ["skipped"], "日志恰好一次 `skipped`：%s" % r["events"])

print("== C. 开了 1x + 持续快速运动：只进一次 L2 ==")
r = sim(lambda t: True, allow_1x=True)
check(r["events"] == ["L2"], "事件 %s（1 次进入，无来回）" % r["events"])
check(abs(r["one_share"] - 1.0) < 0.05,
      "k=1 占比 %.2f（进 L2 后一直保持）" % r["one_share"])

print("== D. 快速运动 30 s 后静止：3 s 才退出，之后不再抖 ==")
r = sim(lambda t: t < 30000, allow_1x=True, duration_s=120)
check(r["events"] == ["L2", "L2_exit"], "事件 %s（进 1 次 / 出 1 次）" % r["events"])
check(r["changes"] == 2, "换档 %d 次（SetEnabled 2 次）" % r["changes"])
check(r["k"] == 3, "退出后回到 k=%d" % r["k"])

print("== E. Q2 的形状 1：运动阈值逐拍交替 -> 一次都不换 ==")
r = sim(lambda t: (t // 1000) % 2 == 0, allow_1x=True)
check(r["changes"] == 0, "交替 180 s 换档 %d 次（应为 0：进入要连续两拍）" % r["changes"])
check(r["events"] == ["L1"], "只有 L1（原地不动）：%s" % r["events"])

print("== F. Q2 的形状 2：悬在 2%% 附近（60%% 的拍是快速） ==")
rng = random.Random(20261129)
flags = [rng.random() < 0.60 for _ in range(180)]
r = sim(lambda t: flags[(t // 1000) % 180], allow_1x=True)
rate = r["changes"] * 60.0 / 180.0
check(rate <= 2.0, "换档 %d 次/180 s = %.1f 次/分钟（判据 <=2）" % (r["changes"], rate))
check(r["events"].count("L2") - r["events"].count("L2_exit") in (0, 1),
      "进入/退出成对（允许最后一次仍在 L2）：%s" % r["events"])

print("== G. 短脉冲：进 L2 后 3 s 内不许退出，退出后 3 s 内不许重进 ==")
r = sim(lambda t: (t // 1000) % 4 in (0, 1), allow_1x=True)
rate = r["changes"] * 60.0 / 180.0
check(rate <= 2.0, "2 s 脉冲串：%d 次/180 s = %.1f 次/分钟" % (r["changes"], rate))

print("== H. f 回到 f_q 以上：L2 立刻交还速率决策 ==")
state = Ladder()
for t in (0, 1000, 2000, 3000):
    k = state.decision(t, 3, True, True)
check(k == 1 and state.active, "先进入 L2（k=1）")
k = state.decision(4000, 3, True, True, f_below_q=False)
check(k == 3 and not state.active, "f>=f_q 的那一拍直接回到 k=%d（不残留 1x）" % k)
# 重新低于 f_q 后，进入 dwell 从头攒：第一拍不够 1 s，第二拍才进。
k = state.decision(5000, 3, True, True)
check(k == 3, "刚回到低 f 的第一拍：k=%d（dwell 从头攒）" % k)
k = state.decision(6000, 3, True, True)
check(k == 1, "连续 1 s 快速运动后 -> 可重进 L2（k=%d）" % k)

print("\n%d checks, %d failure(s)" % (checks, fails))
sys.exit(1 if fails else 0)
