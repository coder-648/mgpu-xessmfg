# 重写规划（Rewrite Plan）

> **开始落地**：新对话直接用 [`KICKOFF.md`](KICKOFF.md) 作为第一条指令；
> P0–P7 全部完成前不做真机测试（P8 需用户明确启动）。

本目录是 `mgpu_xessmfg` 的**唯一规划来源**：先有文档与契约，再有代码。
源码参照是 `lock_frame/`（基础管线）与 `dynamic_frame/`（管线 + 动态控制）；
新工程**不复制**它们的源码，只复刻逻辑并用测试证明等价。

## 近期交接（按时间）

- [`55_PERF_MATRIX_PLAN.md`](55_PERF_MATRIX_PLAN.md) —— 复现台矩阵与 perf 结论。
- [`56_ROUND_SUMMARY_2026-12-15_AND_2077_PLAN.md`](56_ROUND_SUMMARY_2026-12-15_AND_2077_PLAN.md) —— 2026-12-15 总结与 CP2077 真机方案。
- [`57_ROUND_SUMMARY_2026-12-16.md`](57_ROUND_SUMMARY_2026-12-16.md) —— **2026-12-16 本轮总结 + 真机测试交接**（lag0 重影修复、配对 v1/v2 + OF 降级、1X 纯显示/120Hz 全程上限、k 换档守卫、复现台结果与启动步骤）。
- [`58_WGC_LOWLAT_LANE_SUMMARY_2026-12-19.md`](58_WGC_LOWLAT_LANE_SUMMARY_2026-12-19.md) —— **2026-12-19 WGC 低延迟档 + capture lane 总结**（颜色/MV/DP 指纹验证、残影根因修复、lane/lowlat 默认、真机结果与后续）。

## 阅读顺序

1. [`00_STRATEGY.md`](00_STRATEGY.md) —— 为什么重写、策略、硬规则、里程碑总览。
2. [`01_PIPELINE_MAP.md`](01_PIPELINE_MAP.md) —— 双卡链路一张图 + 13 块清单（10–22）+ 依赖/所有权。
3. [`02_INVARIANTS.md`](02_INVARIANTS.md) —— 全局不变量 I1–I8、传输约束、热线程纪律、禁止机制。
4. [`03_BASELINE_VERSIONS.md`](03_BASELINE_VERSIONS.md) —— 两版逐文件/行号事实对照。
5. [`04_RESIDUE_LEDGER.md`](04_RESIDUE_LEDGER.md) —— 残留机制/缺陷台账（保留/修/删）。
6. [`05_OVERALL_DESIGN.md`](05_OVERALL_DESIGN.md) —— 端到端时序、线程模型、预算、失败域、模块所有权。
7. [`06_EXECUTION_PLAN.md`](06_EXECUTION_PLAN.md) —— **完整落地规划**：WBS、依赖/关键路径、验收门禁、工时、风险。
8. [`07_COMPONENT_INDEX.md`](07_COMPONENT_INDEX.md) —— 重写树每个头/源/测试/工具/脚本的归属与状态。
9. 逐块：`10_SEAM` → `11_RECORD` → `12_SHARED` → `13_COPY_CODEC` →
   `14_COLOUR` → `15_MV_DEPTH_OF` → `16_UI_HUDLESS` → `17_CONSUMER_XEFG` →
   `18_CONTROL` → `19_METRICS` → `20_BUILD_TEST` → `21_SHELL_UI` → `22_AUX_DIAGNOSTICS` →
   `23_TESTHARNESS`（真机测试目录 E:\mgpu_trackb_test）→
   `24_OVERLAY_INPUT`（叠加窗口 / OSD / 输入穿透）→
   `25_CONSUMER_SCHEDULE`（XeFG + VRR 整体调度模型）→
  `26_CONSUMER_V2`（双卡“单卡等价”消费端 v2：线程/环/池/credit 设计与落地清单）→
  `27_CONSUMER_V3`（单线程 + 自持交换链 + VRR 窗口，当前可跑版本）→
  `28_VRR_HOST`（把 VRR 抬到消费者整体：先做能 VRR 的窗口宿主，再装采集→FG→呈现）→
  `29_XEFG_PACING_TAKEOVER`（XeFG 批内逐帧节奏接管：hook present thunk 把中间生成帧交回
  provider 自己的调度器；x3/x4 批次挤压的系统性修复）→
  `30_DUALGPU_FLIP_METERING`（DPL-Pacer→帧级 meter→OptiScaler 目标→全状态 cap→握手；§30.9–30.14 真机结论）→
  `32_HANDOFF_VRR_METERING`（双卡 VRR 输出节拍 P29 的交接：已达标/未解/弯路/下一步）→
  `33_ROLE_SESSION_CONTROL_PLANE`（角色/会话/动作表：生产者自治 vs 消费者连接运行、租约判活、
  多卡多任务扩展位；纯核 `session.h` + 离线单测）→
  `34_FSR_LANE_REGULATOR`（FSR-lane 专线：H 固定 → cap=H/k 派生 → 窗口级 k 搜索；
  固定 T 断掉 credit 反馈环，消掉 30×3 棘轮；纯核 `k_gear_sw.h` + 离线单测）→
  `35_PROBE_POLICY_AND_PRESENTER`（下探策略修正：余量+长驻留+逐档退避；以及
  presenter/interpolation 双线程结构项的可行性判定 —— v2 失败教训与 FSR3 官方对照）→
  `36_JITTER_FLICKER_ANALYSIS`（抖动/闪烁归因：**输出侧网格相位**，与采集侧无关；displaced 4.2%→4.8% 的实验）→
  `37_CONSUMER_V4_NONVRR`（v4 决策：不再依赖 VRR，把"贴面板翻转"换成"贴名义 vblank"；V0–V3 分步）→
  `38_HANDOFF_CONSUMER_V4`（交接：输入链 1X（strip+fake player+8 钩子）、tag lane、开关表、落点）→
  `39_CONSUMER_V4_V0`（第 ② 轮落地 + **六轮真机对照 + §17 v4 定版**：开环 limiter / 面板网格 / k 禁下探 / 关键路径与天花板结论）→
  `40_CONSUMER_V4_TEST_PLAN`（v4 的唯一测试口径：L0 纯核 / L1 离线 / L2 真机阶梯 S0–S6、判据总表、失败决策树）→
  `41_OPS_AUDIT_PRESENT_PATH`（**呈现路径操作审计**：30×4 下 producer 33.33ms ✅ / consumer 38.7–39.4ms ❌ 的
  逐操作账、δ=5.4–6.1ms 的三种机制（Sleep 过冲 / perNs 偏大 / lead < Present 成本）、
  决定性测量与 M1–M7 改动清单。**下一轮先做 M1（零代码）**）→
  `42_LOCK_FRAME_PRESENT_REFERENCE`（**以 lock_frame 为基线**：它 4K 40×3（25ms）达标的
  真实原因是"每批只 Present 1 次 + maxlat=1 + buffers=2 + 帧首等待"；我们 own presenter 的
  k 次 copy+Present 把 5.8ms 额外开销加在 33.33ms 上 = δ。给出 L1–L6 与零代码 A/B 矩阵 R1–R4）。
10. [`99_ROADMAP.md`](99_ROADMAP.md) —— 里程碑、验收、本次落地清单与风险回退。

## 每块文档的固定结构

```text
职责与边界 → 验证版事实（文件/行号） → 失败模式/已知缺陷
 → 重写方案（接口/文件/规则） → 验收（离线 + 真机） → 当前状态
```

> 例外：块 20 是构建/部署块，结构为“职责 → 目标 → 构建/配置/部署/测试 → 验收 → 失败模式”；
> 块 21/22 的“重写方案”按组件分节。其余块必须满足上述固定结构。

## 状态看板（2026-12，本次会话后）

| 块 | 文档 | 离线实现 | Windows 编链 | 真机 |
|---|---|---|---|---|
| 10 注入/代理 | ✅ | 🟡 接口+shim | ✅ | ⏳ |
| 11 记录/标签 | ✅ | 🟡 接口+harvest 等价 | ✅ | ⏳ |
| 12 共享/槽 | ✅ | ✅ 环/协议 + 本次 `stream_plan`；❌ 协议未统一（12.6） | ✅ | ⏳ |
| 13 拷贝/码流 | ✅ | ✅ v2.2 码流（本次）；❌ 未接 producer/consumer | ⏳ 接线 | ⏳ |
| 14 颜色 | ✅ | ✅ 参考实现 + ColourBridge 接口 | ⏳ pass | ⏳ |
| 15 MV/depth/OF | ✅ | ✅ 参考 + `stream_plan` | ⏳ pass | ⏳ |
| 16 UI/HUDless | ✅ | ✅ 参考 + `ui_patch`（本次） | ⏳ pass | ⏳ |
| 17 消费端 XeFG/呈现 | ✅ | ✅ 策略/backend；🟡 main 仍是骨架 | ✅ | ⏳ |
| 18 控制 | ✅ | ✅ 纯核；🟡 运行时接线（w/cap/shift_gen 未接） | — | 🔬 |
| 19 指标 | ✅ | ✅ sink/writer/telemetry | 🟡 | ⏳ |
| 20 构建/部署/测试 | ✅ | ✅ CMake/ctest/脚本 | ✅ | — |
| 21 外壳 UI/安装 | ✅ | ⏳ 纯逻辑待落 | ⏳ | ⏳ |
| 22 辅助/诊断 | ✅ | 🟡 参考/规划 | ⏳ | ⏳ |
| 24 叠加/OSD/输入穿透 | ✅ | ✅ 纯策略 + consumer 接线（本次） | ⏳ 编译验证 | ⏳ |
| 25 消费端批调度 | ✅ | ✅ 纯逻辑 + 单测（本次）；consumer 接线待 P-S2 | — | ⏳ |

图例：✅ 完成 · 🟡 部分 · ⏳ 待做 · 🔬 需真机。

## 事实等级（防止“文档一错全错”）

| 等级 | 含义 | 例子 |
|---|---|---|
| **A 代码事实** | 有 `file:line` 且被本次审计核对 | FSM 在 `040`、限帧 `next+=tick`、`ready` 恒 0 |
| **B 真机事实** | 有历史日志/CHANGELOG 依据，但当前环境无法复跑 | `acc_p50≈tick` 的目标、x2 88→60、4K 预算 |
| **C 设计目标** | 本工程要达成的约束，不是现状 | `K_drop_oldest=0`、UI patch <10%、启动 1 s |
| **D 待验证** | 必须在真机/实验中确认，**不得**据此改控制核 | 单像素 marker 抗滤镜、WGC 抖动来源、`090` 模型、XeFG 库内 pacer |

规则：
1. 写“事实”必须能给出 A/B 依据；只有 C/D 依据时明确标注。
2. D 类结论只能进入实验计划（99 的风险/下一步），不能进入 `02/_18_` 的硬规则。
3. 每次真机回来，把 D 升级为 A/B 或删除；不要把猜测留在文档里。

当前 D 类清单：`14` 的 marker/repair 面积、`17` 的库内 pacer、`22.3` 的 `--dyn-mfg`
行为、`21` 的 UI 行号（近似）、`05` 的 4K 预算（估算）。

## 文档自检（每次改文档后跑）

本次审计覆盖 120 处 `file:line` 引用，全部能解析到文件且行号存在；另检查
`mgpu_xessmfg/` 下全部 include/src/tests/tools/shaders：**0 个文件未在文档中归属**
（见 `07_COMPONENT_INDEX.md`）。人工抽查修正了：
多处“文件对、行号/归属错”的问题（FSM 在 `040` 不在 `160`、marker 修复、
FFX 引入、quirks 默认值、colour shared 死路径、validity 与所有权、WGC 颜色格式），
并补齐了整体设计（05）、UI（21）、辅助/诊断（22）三块。

```bash
# 1) 所有 file:line 引用是否存在（在 docs/rewrite 下运行）
python3 - <<'EOF'
import re,os
root='/home/cainiao/m_local/mgpu'
dirs=['dynamic_frame','lock_frame','', 'mgpu_xessmfg']
subs=['','modules','producer','include','faker_fg','shaders','ui','xefg_mfg','docs']
def resolve(rel):
    for b in dirs:
        base=os.path.join(root,b) if b else root
        for s in subs:
            p=os.path.join(base,s,rel)
            if os.path.isfile(p): return p
    return None
bad=[]
for fn in sorted(os.listdir('.')):
    if not fn.endswith('.md'): continue
    for m in re.finditer(r'`?([0-9A-Za-z_./]+\.[a-z]+):(\d+)', open(fn).read()):
        rel,ln=m.group(1),int(m.group(2)); p=resolve(rel)
        if not p: bad.append((fn,rel,ln,'missing')); continue
        n=sum(1 for _ in open(p,errors='ignore'))
        if ln>n: bad.append((fn,rel,ln,f'>{n}'))
print('\n'.join(map(str,bad)) or 'all refs ok')
EOF
# 2) 状态看板与本目录文件是否一一对应
ls *.md
```

## 维护规则

- 改控制核前先改 `02_INVARIANTS` / `04_RESIDUE_LEDGER`；禁止“直接改代码再补文档”。
- 删除类残留（R1–R8、P1/P4）不得复活；需要新机制时先在 `99_ROADMAP` 立项。
- 每个块完成后回填“当前状态”与本表；验收数据写进对应块文档，不写进代码注释。
- 旧仓只作行为规范；任何“从旧仓复制源码”的提交都不接受。
