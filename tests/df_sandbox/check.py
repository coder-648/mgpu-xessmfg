#!/usr/bin/env python3
"""沙盒自检：把「本轮真机上看到的动态场景症状」固化成仿真里的断言。

为什么用仿真里的断言（而不是真机复现）：真机一轮 50 分钟、波形不可重复；
这里的场景是确定的，所以"症状存在"可以变成回归条件——改策略时它会告诉你
"这个症状被治好了"或"你把另一个症状放大了"。

每条断言都对应一条 ROUND10 的真机观察：

  A1  wave_slow（52±8，25 s）  -> 内容率被钉在 40（k=3），利用率 0.77   == F1 的 40.0 fps
  A2  wave_edge（60±2，10 s）  -> 2↔3 在死区边界来回                   == 预测的失败模式 2
  A3  step_up（30→60）         -> 换档次数与错档时间                      == R4 的台阶响应
  A4  探针的量化步长 2.86 Hz    -> 比 2↔3 的死区（0.6 Hz）宽 4 倍以上   == B1 的 ±4% 抖动
  A5  beat56 无迟滞 -> 反复翻；加迟滞 -> 0 次                            == B1 的 9 次/150 s
  A6  perfect 测量下 A1 不变   -> 冻结是**设计**（量化），不是测量误差
"""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from sim import Sim, Policy, build, SCENARIOS  # noqa: E402

checks = 0
fails = 0


def check(cond, msg):
    global checks, fails
    checks += 1
    if not cond:
        fails += 1
    print("[ %s ] %s" % ("ok" if cond else "FAIL", msg))
    return cond


def run(scenario, pol, dur, measure="real"):
    return Sim(scenario, pol, measure=measure, duration_s=dur).run()


print("== A1. wave_slow：内容率被量化钉在 40（F1 的 40.0）==")
r = run("wave_slow", Policy(), 120)
check(abs(r["content_fps"] - 40.0) <= 1.0, "content %.1f fps（k=3 -> 40.0）" % r["content_fps"])
check(r["rate_util_p50"] < 0.85, "对真值的利用率 %.2f < 0.85（52 fps 只用了 40）" % r["rate_util_p50"])
check(r["switches"] <= 2, "换档 %d 次（不追波动）" % r["switches"])

print("== A2. wave_edge（60±2）：估计器决定它抖不抖 ==")
cur2 = run("wave_edge", Policy(), 120)
est2 = run("wave_edge", build("fix_est"), 120)
check(est2["switches"] <= cur2["switches"],
      "端点估计 %d 次 <= 计数估计 %d 次" % (est2["switches"], cur2["switches"]))
check(est2["content_fps"] >= cur2["content_fps"],
      "内容率 %.1f >= %.1f（估计更准 -> 更敢用高档）" %
      (est2["content_fps"], cur2["content_fps"]))

print("== A3. step_down（60→30）：换档次数与错档时间 ==")
cur3 = run("step_down", Policy(), 120)
est3 = run("step_down", build("fix_est"), 120)
check(est3["switches"] < cur3["switches"],
      "端点估计 %d 次 < 计数估计 %d 次" % (est3["switches"], cur3["switches"]))
check(est3["wrong_k_pct"] <= cur3["wrong_k_pct"],
      "错档时间 %.1f%% <= %.1f%%" % (est3["wrong_k_pct"], cur3["wrong_k_pct"]))

print("== A4. 探针量化：计数 2.86 Hz vs 端点 0.1 Hz ==")
step_hz = 1000.0 / 350.0
band_hz = (0.98 - 0.97) * 120.0 / 2.0        # k=2 的 2↔3 死区：58.2..58.8
check(step_hz > 4.0 * band_hz,
      "计数法量化 %.2f Hz > 4x 死区 %.2f Hz（判据比传感器细）" % (step_hz, band_hz))
r55c = run("beat55", Policy(probe_est="count"), 60)
r55e = run("beat55", Policy(probe_est="endpoint"), 60)
vc = sorted(set(r55c["probe_samples"]))
ve = sorted(set(r55e["probe_samples"]))
spread = lambda v: (v[-1] - v[0]) / v[0] if len(v) > 1 else 0.0
check(spread(vc) > 0.04, "计数法：%s（%.0f%% 的假差异）" % (vc, 100 * spread(vc)))
check(spread(ve) < 0.01, "端点法：%s（%.1f%%）" % (ve, 100 * spread(ve)))

print("== A5. beat56：估计器一修，抖动消失 ==")
b0 = run("beat56", Policy(beat_max=10), 120)
b1 = run("beat56", Policy(beat_max=10, probe_est="endpoint"), 120)
check(b0["switches"] >= 10, "计数法 %d 次/120 s" % b0["switches"])
check(b1["switches"] <= 2, "端点法 %d 次" % b1["switches"])
check(b1["content_fps"] > b0["content_fps"] + 3.0,
      "内容率 %.1f > %.1f（真的不节流了）" % (b1["content_fps"], b0["content_fps"]))

print("== A6. 冻结是**采样**造成的：完美测量下它会跟随 ==")
rp = run("wave_slow", Policy(), 120, measure="perfect")
check(rp["switches"] >= 3, "perfect 下 %d 次换档（真值 44..60 会跨 58.2/58.8）" % rp["switches"])
check(rp["content_fps"] > r["content_fps"] + 2.0,
      "perfect 内容率 %.1f > real %.1f（真实探针最高只读到 %.1f）" %
      (rp["content_fps"], r["content_fps"], max(r["probe_samples"] or [0])))
check(max(r["probe_samples"]) < 120.0 * 0.98 / 2.0,
      "真实探针样本 %s 全部 < 58.8（8 s 采样 + 2.86 Hz 量化错过了峰值）" %
      sorted(set(r["probe_samples"])))

print("== A7. 时序链模型：切档时序决定第一批有没有空洞 ==")
import importlib.util as _ilu
_tl_path = os.path.join(HERE, "timeline.py")
_spec2 = _ilu.spec_from_file_location("timeline", _tl_path)
tl_mod = _ilu.module_from_spec(_spec2)
_spec2.loader.exec_module(tl_mod)


def first_after(batches, events, k_new):
    t0 = next((e["t_ms"] for e in events if e.get("kind") == "k_switch"), 0.0)
    seq = [b["out_vb"] for b in batches if b["t_ms"] > t0 + 0.5][:3]
    return seq[0] if seq else None


p = tl_mod.P(render_ms=16.7, depth=2, T=30.0)
b_imm, ev_imm = tl_mod.TL(p, [(10.0, 3)], "immediate").run()
b_cho, ev_cho = tl_mod.TL(p, [(10.0, 3)], "choreographed").run()
check(first_after(b_imm, ev_imm, 3) != 3,
      "immediate：第一批跨 %s 个 vblank（≠k，就是真机 hold 4/5 的来源）" %
      first_after(b_imm, ev_imm, 3))
check(first_after(b_cho, ev_cho, 3) == 3,
      "choreographed：第一批正好跨 %s 个 vblank" % first_after(b_cho, ev_cho, 3))
check(any(e.get("kind") == "fg_call" for e in ev_imm),
      "换倍率调用成本进了 events（fg_call）")

print("\n%d checks, %d failure(s)" % (checks, fails))
sys.exit(1 if fails else 0)
