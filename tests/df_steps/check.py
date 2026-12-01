#!/usr/bin/env python3
"""A5 的算术自检：失败记忆必须**按档位**、用**输出**口径、且随"新目标"清空。

为什么需要：全局单槽的失败记忆会把"在 k=4 上失败"变成"任何换档都封住"，
而且换限帧（新目标）也照样封 —— 第六轮 T7 的第二段台阶就是被这么拖住的。
这里把 C++ 里那段逻辑逐字重写成 Python 并钉住三条性质：

  1. 失败只封**目标那一档**（不是所有档）；
  2. 封禁的前提是"输出没变好"（`out_now < out_at_fail × 1.08`），不是拿输入比；
  3. 目标（`intent`）一变，所有档的等待与记忆清零。
"""
import os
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


class Steps:
    """与 C++ 的 DfStep s_steps[8] 同构。"""
    def __init__(self):
        self.st = {k: {"out": 0.0, "until": 0, "backoff": 3000} for k in range(8)}

    def fail(self, k, out, now):
        s = self.st[k]
        s["out"] = out
        s["until"] = now + s["backoff"]
        s["backoff"] = min(60000, s["backoff"] * 2)

    def ok(self, k):
        self.st[k] = {"out": 0.0, "until": 0, "backoff": 3000}

    def blocked(self, k, out_now, now):
        s = self.st[k]
        return s["out"] > 0.0 and now < s["until"] and out_now >= 0.0 and out_now < s["out"] * 1.08

    def clear_all(self):
        self.__init__()


print("== A. 源码结构（防止文档/代码脱节） ==")
src = open(SRC, encoding="utf-8", errors="ignore").read()
check("static DfStep   s_steps[8];" in src, "按档位的记忆数组在源码里")
check("stp.out_at_fail * 1.08" in src, "封禁门用输出 ×1.08（不是 f_cap）")
check("stp.reason == 2" in src and "stp.seal_f_avail" in src,
      "欠供型封档按证据解锁（v0.1.19/R16）")
check("intent changed (%u Hz) - clearing all step memories" in src, "新目标清空在源码里")

print("== B. 失败只封目标那一档 ==")
S = Steps()
S.fail(4, out=96.0, now=1000)
check(S.blocked(4, 96.0, 2000), "k=4 在 out=96 失败 -> 2000ms 时 k=4 仍被封（封到 4000）")
check(not S.blocked(3, 96.0, 2000), "同一时刻 k=3 **不**被封（旧版全局槽会误封）")

print("== C. 封禁的前提是「输出没变好」 ==")
check(S.blocked(4, 96.0 * 1.07, 2000), "out 变成 102.7（< 96×1.08=103.7）-> 仍封")
check(not S.blocked(4, 96.0 * 1.09, 2000), "out 变成 104.6（> 103.7，负载真的变轻）-> 放行")
check(not S.blocked(4, -1.0, 2000), "没有输出数据（-1）-> **不**封（不凭坏数据拦决策）")

print("== D. 退避按档位各自翻倍、到期自动放开 ==")
S2 = Steps()
S2.fail(4, 96.0, now=0)          # until=3000, backoff->6000
check(S2.st[4]["until"] == 3000 and S2.st[4]["backoff"] == 6000, "第一次失败：封 3 s，退避 6 s")
check(not S2.blocked(4, 90.0, 3500), "3 s 到期后放行")
S2.fail(4, 96.0, now=4000)       # until=10000, backoff->12000
check(S2.st[4]["until"] == 10000, "第二次失败：封 6 s（6000 + 4000）")
check(S2.st[3]["until"] == 0, "k=3 从来没被碰过")

print("== E. 兑现会清掉该档的记忆 ==")
S3 = Steps()
S3.fail(3, 100.0, now=0)
S3.ok(3)
check(not S3.blocked(3, 90.0, 0), "k=3 兑现后不再被封")
check(S3.st[3]["backoff"] == 3000, "退避复位到 3 s")

print("== F. 新目标清空一切 ==")
S4 = Steps()
S4.fail(2, 90.0, now=0)
S4.fail(4, 96.0, now=0)
S4.clear_all()
check(not S4.blocked(2, 90.0, 10) and not S4.blocked(4, 96.0, 10), "清空后两档都不再封")

print("\n%d checks, %d failure(s)" % (checks, fails))
sys.exit(1 if fails else 0)
