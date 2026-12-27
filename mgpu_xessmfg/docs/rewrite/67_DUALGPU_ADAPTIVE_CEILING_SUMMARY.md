# 67 双卡链路动态自适应帧上限（CeilingSelector）：阶段总结与交付（2026-12-21）

> 关联：`63`（交接）/`64`（设计与 E1–E5）/`65`（成本与埋点审计）/`66`（算法设计与 V1–V17 实验记录）。
> 本文是这一阶段（自适应帧上限算法）的**收口文档**：最终设计、配置面、验证结论、已知问题与下一步。

## 1. 目标与硬约束
- 硬约束：H1 无缝（每 vblank 一帧，无重复/跳格）、H2 贴顶 `C' = C(1−C/3600)`（120→116）、
  H3 可行（补帧卡 `exec(k)+ovh ≤ (1−γ)·k/C'`、供给 `k·F_tail ≥ C'`）、H4 可解释可回退。
- 软目标：可行下**最小 k**（高原始帧率、低延迟）。**丢帧交给 FG 性能优化去做**：selector 不凭固定
  余量猜着升档，升档看实测证据。

## 2. 最终组件（代码）
| 组件 | 文件 | 说明 |
|---|---|---|
| 控制核 | `include/mgpu/runtime/k_ceiling.h` | `CeilingSelector` 纯头文件、无平台依赖、可 Linux 单测 |
| 单测 | `tests/test_k_ceiling.cpp` | T1–T20，**70 passed / 0 failed** |
| 宿主接线 | `src/runtime/host_present_win.cpp` | 每批构造 Input、k 下发（fg.set_interp/set_enabled/ctl.set_fixed/df_lim_k）、事件日志 |
| 能力/显示真值 | 同上（`GetFrameStatistics` 差分） | out 长窗 0.6s + 短窗 0.18s + `settled`（跨度≥0.4s）+ slip（ΔRefresh−k 带符号） |
| 消费卡 exec | `src/runtime/own_presenter_win.cpp` | 每批 GPU timestamp query（16 槽环）；`prewarm_tick` 让预热期也能解析 |
| 限帧器/相位 | `rate_limiter.h`、`vblank_pll.h`、`xm_prod_util_win.cpp` | set_tick 保相位、set_grid_stride 保 lock、可中断等待 |
| 验收工具 | `tools/perf/win/analyze_flip_trace.py`（v2） | 计数器守恒口径（ΔPresent/ΔRefresh）、贴顶过滤、换档窗判据、启动 0.5s 豁免 |

## 3. 控制逻辑（V13 之后的最终形态）
- **状态机**：`INIT`(0.4s/16 批) → `STEADY` → `TRANSITION`(skip 6 批) → `VERIFY`(16 批) → `STEADY`/`UNDO`；
  `UNDO` 回旧 k 并 `DOWN_BLOCKED`（直到 F_tail 提升 8% 或布局/场景事件）；`layoutReset` 重置供给/容量/暖机；
  生命周期冻结（菜单/1X/无 FG）。
- **两个独立估计器**：供给 `F_tail = 1/P90(capFrameMs)`（1.5s 窗，8 样本）；消费卡容量表 `exec+ovh` p90
  （64 样本窗，**只记满速 + 暖机后样本**）。
- **升档**（安全方向）：`starved`/out 掉（长窗 8% 或短窗 0.18s 2 批）/`underCap`/**slip 证据**（3s 窗口
  `Σslip ≥ 2` 且 `Σslip ≥ 3%·窗口批数·k`）/余量兜底（`ConsP90 > (1−γ)·k/C` 连续 4 批）；暖机跳档
  `nk = ceil(curK·target/out)`（不再一律 kmax）。
- **降档**（需证据）：供给余量 `(k−1)·F_tail ≥ target·(1+3%)` + 容量已证明 + 当前贴顶 + dwell 1.2s；
  校验要求 `out ≥ target·(1−3%)` 且观测窗 `settled`（跨度≥0.4s）；失败撤销并阻断。
- **参数默认**：`target=116`、`kmin=2`、`kmax=6`、`start_k=4`、`eps_down=0.03`、`gamma_cons=0.03`、
  `verify_tol=0.03`、`warmup_ms=5000`、`slip_window_ms=3000`、`slip_lost_frac=0.03`、
  `proactive_mode=evidence`。

## 4. 环境变量（默认关/默认值；PURGE 已纳入 `run_pbz_replay_win.py`）
| env | 作用 |
|---|---|
| `MGPU_K_CEILING=1` | 启用 CeilingSelector（关闭旧 KSelector/legacy planner；`MGPU_K_SELECTOR=0` 仍可回退旧路径） |
| `MGPU_K_CEIL_PREWARM_MS` / `_MIN_MS` / `_STEADY_N` | 启动前 masked warmup：max / min（1500ms）/ 稳态样本数（6） |
| `MGPU_K_CEIL_WARMUP_MS` | selector 暖机门控（默认 5000；有 prewarm 时默认 1000） |
| `MGPU_K_CEIL_CAP_FPS` / `CAP_MODE`（auto/period/work/nowait） | 供给能力源（实验注入或 producer cap） |
| `MGPU_K_CEIL_PROACTIVE=off/evidence/margin`（`CAP_UP=0` 兼容） | 主动升档策略 |
| `MGPU_K_CEIL_GAMMA` | 补帧卡余量兜底 γ（默认 0.03） |
| `MGPU_PACING_TRACE` / `EVENT_TRACE` / `LIM_TRACE` / `FLIP_TRACE` | P0/P1 埋点（pacing/events/lim/flip CSV） |

## 5. 验证结论（复现台，trace 全开）
- **显示真值口径**：逐 Present 读 `fs_sync` 有采样混叠（假 16.67ms gap）；改为**计数器守恒**后：
  1080p 固定 k3 53.3s：`dPres=dRefr=6395`（0 丢），k2 53.3s：0 丢 → 稳态"偶发漏 vblank"是误报。
- **换档能力**：`k` 在任何档位切换的 show 窗口 ±0.3s 内 `switch_lost=0`（1080p）；
  4K k5：`V13c/V17` 达 **dPres=dRefr（0 丢，10–11s）**，exec p50 33–34ms（余量 21%）。
- **回退/无感**：降档失败（hz29.5+CAP45 / hz40+CAP60 WORK_FRAC）→ verify 失败 → undo + blocked，
  不再振荡（verify_tol=3% 修复了"94% 输出被误判成功"）。
- **启动**：masked prewarm（exec 稳态判据）1080 约 3.4s、4K 约 6–7s 结束；4K k4 的 exec 从 33–50ms
  降到 ~30ms；暖机跳档按估算直达 k5（不再 kmax）。
- **主动升档**：γ 15%→5%→3%，配合 slip 比例判据（3%）——4K k4（丢帧率 12.5%）会升 k5；
  4K k5 偶发单次 slip 不再推到 k6。

## 6. 已知问题 / 待标定
1. 4K 满速 bench 波动大（V13c 0 丢 vs V15b 51 丢，同配置）——预热时长/稳态判据与系统负载相关；
   需真机标定 `PREWARM_MS/MIN_MS/STEADY_N`。
2. `verify_tol=3%`、`slip_lost_frac=3%`、`gamma_cons=3%` 均为复现台标定值，**真机需用
   `k_ceil_request` 的 `trigger/slip/margin` + `k_ceil_state` + flip trace 复核**。
3. 真机 P1 能力信号：producer `work_p50`（P2-5 三时间戳）已是渲染侧近似；bench 的 harness 睡眠
   伪影使 `CAP_MODE=work` 不可直接照搬，真机需 A/B 验证 `auto` vs `work`。
4. `credit_stall`、`ring_avail` 在 pacing trace 里仍是占位 0（P1 待接）。

## 7. 下一步（真机阶段）
> 具体操作见 `68_DUALGPU_CEILING_REAL_TEST_PLAN.md`（部署检查 / `run_pbz_ceiling.bat` / T0–T5 / 判据）。
1. 真机 PBZ 短跑：`MGPU_K_CEILING=1` + trace，观察 `trigger` 分布、`slip`、`exec` 与 flip 计数器；
2. 标定 prewarm 与 γ/slip 阈值；
3. 收尾回归（1080/4K、菜单 1X、随机波动），通过后默认启用并保留 `MGPU_K_SELECTOR=0` 回退。
