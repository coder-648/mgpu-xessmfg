# 历史探针（不参与正式构建）

这些程序是各里程碑用来**验证某一层是否可行**的最小样例，保留它们是因为
`docs/findings/` 里每条结论都指向"当时用哪个程序测的"。**它们不进任何发布物。**

| 目录 | 当时在验证什么 | 对应里程碑 |
|---|---|---|
| `m0_probe/` | 同一块卡能否把跨适配器堆 `OpenExistingHeapFromFileMapping` | M0 |
| `m0b_transport/` | 两块卡之间的 fence 能不能等到 | M0 |
| `m0c_payload/` | 真的往跨卡堆里搬一张纹理 | M0.3 |
| `m1_transport/` | 命名映射 + 循环 fence 的完整搬运 | M1 |
| `bridge_probe/` | 消费端空转（只拿帧、不插帧）的基线 | M4 |
| `swapchain_leak/` | 纯 DXGI flip 链（无 XeFG / XeLL / WGC）每次 flip 的 host 分配：AMD 13.4 KB/flip、NVIDIA 0.0（`DESIGN_RENDER_SIDE` §7.19） | 2026-11-28 泄漏定厂商 |
| `../src/m2_probe/` | ReShade add-on 里读 NGX 参数（MV/深度/jitter） | M2 |
| `../src/m3_depth/` | ReShade 深度纹理的格式与时效 | M3 |
| `../src/bridge/osd_test.cpp` | 覆盖窗口 / DirectComposition / OSD 自绘 | M4 |

构建：

```bash
./scripts/build_m0.sh m0c_payload      # -> build/m0c_payload.addon64 或 .exe
./scripts/build_osd_test.sh            # -> build/osd_test.exe
```

## 纯计算仿真（参与回归）

`cadence_core/` 不是探针，而是动态逐帧控制律的**确定性回归**：不依赖 Windows，
覆盖 `J=2..9` 任意上限、fillable / cap-limited / input-limited 三种 regime、
切换成本 0/1/2 与双卡成本上限。

```bash
tests/cadence_core/run.sh        # Linux / WSL：g++ -std=c++17
tests\cadence_core\build.bat     # Windows：VS 开发者命令行
```

设计与参数见 [`../docs/design/DYNAMIC_CADENCE_ANY_CAP.md`](../docs/design/DYNAMIC_CADENCE_ANY_CAP.md)。

### dynamic_frame 的纯计算回归（含离线分析器）

```bash
tests/dynamic_frame_stats/run.sh     # 38 项：q_meas / CV / 交替 / 游程 / 预算守恒
tests/dynamic_frame_gap/run.sh       # 29 项：发布跳号的判定与 reset
tests/pair_core/run.sh               # 19 项：精确 ID + ms 校验 + ACK
tests/metrics_mv_quality/run.sh      #  4 项：MV 符号/尺度约定（需 numpy）
tests/df_solver/run.sh               # 70 项：清装求解器（三锚点 / 边界 / 单调性 / 回放）
tests/windows_analyze/run.sh         # 55 项：分析器的 per-k / 预测 / 换档窗 / 告警
tests/df_smooth/run.sh               # 20 项：平滑度度量（slip/same/hitch/换档分组）
tests/df_band/run.sh                 # 34 项：k 死区（0.97/0.98）+ 固定点与起点无关
tests/df_judge/run.sh                # 20 项：裁决判据（升档 30% 缺口 / 降档 7% 靠近）
tests/df_steps/run.sh                # 15 项：按档位的失败记忆（只封该档 / 输出口径 / 新目标清空）
tests/df_wave/run.sh                 # 21 项：波动判据（探针去重与散布 / 换档率与方向反转 / f_cap 轨迹 / slip）
tests/df_rate/run.sh                 # 10 项：估计器修复判定（src=4 / 1.25× 闸门 / 探针格子 / 换档阈值）
tests/df_switch/run.sh               # 11 项：切档代价（alt 前后 / hold 桶 / 逐批 out_vb / 调用耗时 / 时间戳同源）
tests/df_ladder/run.sh               # 37 项：画质阶梯 L2（1x 非法时跳过 / 运动 dwell 与 3 s 锁）+ 真代码编译
tests/df_cap/run.sh                  # 214 项：可达速率 / 封档 / 区间 / 欠供 / 量化 / 污染 / 物理闭环 / 回放
python3 tests/df_cap/shadow.py --self-test   # 7 项：AIMD 影子（自检）
python3 tests/df_cap/shadow.py --sweep <metrics_dirs...>  # 真实 windows.jsonl 上对比 recorded / aimd / oracle
tests/df_sandbox/run.sh              # 19 项：策略沙盒 + 时序链模型（切档时序 immediate vs choreographed）
tests/df_scripts/run.sh              # 921 项：df_*.bat 结构 + --flag 存在性 + 文档一致
```

`tests/df_smooth` 用合成 `frames.jsonl` 夹具验证
[`../dynamic_frame/scripts/df_smooth.py`](../dynamic_frame/scripts/df_smooth.py)：
以 DXGI 的 `SyncRefreshCount` 为准，把"这一批有没有正好占 k·m 个刷新"分成
perfect / early / same-vblank / late / stall 五类，输出 `slip/s`、`hitch/s`、
`phase_p99`。设计见
[`../dynamic_frame/docs/SMOOTHNESS_METRIC_2026-11-28.md`](../dynamic_frame/docs/SMOOTHNESS_METRIC_2026-11-28.md)。

`tests/windows_analyze` 用合成 `windows.jsonl` 夹具验证
[`../dynamic_frame/scripts/analyze_windows.py`](../dynamic_frame/scripts/analyze_windows.py)：
`T/V` 反推、hold 分布预测、`PASS/JITTER/FAIL` 三态、换档窗剔除、per1k 加权。

结论对应表：

| 结论 | 证据 |
|---|---|
| 同一进程里创建第二家厂商的 D3D12 设备会死锁 ⇒ 必须拆进程 | `../docs/findings/milestones/M3.2_RESULTS.md` |
| 跨卡 fence 在消费节点读不出来 ⇒ 只能靠 header 发布值 | `../docs/findings/HANDOFF.md` §8.6 |
| WGC 帧池必须"排空取最新"，缩小帧池是裁剪不是缩放 | `../docs/findings/milestones/M4_WGC_RESULTS.md` §5.2 / §5.5 |
| ReShade 只在"至少有一个启用效果"时才调 add-on | `../docs/ops/DEPLOY.md` |
