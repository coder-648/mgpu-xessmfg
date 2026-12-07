# 22 辅助 / 诊断 / 实验开关（Aux & Diagnostics）

## 22.1 职责与边界

不属于数据面主链、但会影响“能不能定位问题/能不能 A/B/会不会误改行为”的模块。
原则：**默认关闭或默认只读；任何辅助机制不得改写控制（18）与呈现（17）的语义。**

## 22.2 逐模块事实与处置

| 源 | 行数 | 事实 | 处置 |
|---|---|---|---|
| `modules/050_shaders` | 459/475 | 运行时创建 PSO；CSO 由构建脚本 `fxc` 编译后以头文件嵌入（`*_cso.h`），exe 不依赖 d3dcompiler | **保留机制**；重写用 CMake 自定义命令生成，构建期校验 hash |
| `modules/070_osd.inc` | 334/445 | 自绘**单行** OSD（GDI→32bpp DIB→`UpdateLayeredWindow`），约 2.5 次/秒，由 `assert_topmost()` 更新，不碰 FG 路径；`--no-osd`；面板定义在 `osd_panel.h` | 保留为可选；默认关闭（测量优先），UI 开关控制 |
| `modules/090_stream_auto` | 317/317 | **第二个慢控制器**：按 WGC age 中位数 + 带宽模型调整 `requested_percent_mv/depth`（只 v15+；变更会清发布帧） | **移出控制路径**；仅作 A/B 工具，默认关；不得影响 k/pace |
| `modules/110_pair_dump` | 311/352 | 名字是 dump，实际还包含 `qpc_ms()` 与 `df_wait_until_ms()`（高精度等待），被 presenter/限帧使用 | **拆分**：时间原语 → `platform/time`；dump 部分 → 诊断 |
| `modules/118_tag_dump.inc` | 318/318 | `--tag-dump N`：把 backbuffer/HUDless/UI/patch/alpha/diff 写成 BMP + meta | 保留（仅显式开启）；不改变 tag |
| `modules/120_dump_of.inc` | 728/728 | 光流 dump/诊断（`--dump-of`） | 保留可选；默认关 |
| `modules/130_input_cache` | 603/604 | 本地输入缓存/退役队列/ack 窗口/预取/独立拷贝队列/`run_frame` 包装 | **归入 12/13**（不是“缓存”这么简单）；重写为 transport 的显式对象 |
| `modules/150_probe_mfg.inc` | 247/247 | MFG 模型/程序选择（`xefg_programs`），与 unlock 配合；`g_mfg_model` 默认 2（keep2x） | 保留但**默认 2x 模型**；≥3x 需显式开启并记录 |
| `modules/025_input_quirks` | 195 + 数据 75 | OptiScaler 游戏表（49 条），映射到 MV 抖动/深度方向/upsample 等；模式 `log/apply/off`，**默认 APPLY** | 重写默认 **LOG**；apply 必须显式并回显生效项；CLI 永远优先 |
| `include/xefg_dynamic_count.h` | 853 | OptiScaler Dynamic MFG 控制器逐字移植；**许可注释自相矛盾**（文件头写 GPL-3.0，`040_cadence.inc:728` 注释写 MIT）；由 `--dyn-mfg` 启用 | **不作为发布路径**；与 `df_k_from_w` 互斥；法律未澄清前不进入发布树 |
| `include/xefg_unlock.h` | 226 | 运行期改写 `libxess_fg/libxell` 机器码以解锁 MFG（法律风险，默认关） | 保留为**可选组件**；必须显式确认、日志警告、不进默认部署 |
| `include/xefg_dyn.h` | — | 运行时加载 `libxess_fg.dll`、打印版本/最大插值数 | 保留（可诊断性） |
| `include/mgpu_output_stats.h` | 188 | 输出节奏纯计算（q_meas/CV/间距分布/游程/预算守恒） | 归入 19；单测已覆盖 |

## 22.3 与控制的关系（最容易出错）

验证版同时存在多套“决定每批张数”的机制：

| 机制 | 实现 | 状态 | 重写处置 |
|---|---|---|---|
| `df_k_from_w` | `040_cadence.inc:2166` + `160_main` 决策 | **唯一发布路径** | 保留（块 18） |
| `--dyn-mfg`（OptiScaler 控制器） | `040_cadence.inc:724-822` | 实验；与 df 互斥 | 删除/实验分支；不得与 df 同时编译进发布 |
| `--interp-auto` | `040_cadence.inc:826+` | 实验（按输入间隔选 N） | 删除 |
| `--interp-cadence` / `--cad-auto` | `040_cadence.inc:205-480` | 实验（逐帧 cadence） | 删除 |
| `--df-beat` | `160_main.inc:3104+` | 非 VRR 分数平均 | 不在发布路径；仅 A/B |
| `090_stream_auto` | `090_stream_auto.inc` | 只改 StreamPercent | A/B only，不进控制 |

> 规则：发布版只允许 `df_k_from_w` 决定 k；任何“另一个控制器”必须编译期或启动期
> 互斥，并在日志明确 `k owner=df`。这一条要写进块 18 的验收。

## 22.4 诊断开关的纪律

1. 默认全部关闭（OSD 默认关、dump 关、trace 关）；开启必须有成本提示。
2. 诊断只读：不得改变 tag 顺序、present 语义、限帧相位、配对重试次数。
3. 输出有上界：BMP dump 仅 N 帧；日志限频；trace 可丢最旧。
4. 每个 dump 带 `meta.txt`（present_id/slot/尺寸/模式/来源），否则无法复盘。
5. 诊断文件写到 exe 同目录的 `dump/`，不得写系统目录。

## 22.5 输入修正（quirks）重写方案

```text
include/mgpu/shell/input_quirks.h   数据表（由生成脚本产出）+ 匹配函数（纯逻辑）
```

- 匹配：exe 名/UE 工程名（大小写不敏感、逗号列表）。
- 输出：一组**显式**修正项（MV jitter、depth inverted、upsample、far plane…），
  由记录层消费；不在控制核里。
- 模式：`off/log/apply`，默认 `log`；`apply` 只应用表里声明且未被 CLI 覆盖的项，
  启动日志逐项回显“applied/skipped(reason)”。
- 验收：同一 exe 的匹配结果稳定；未知 exe 不产生任何修正；CLI 优先。

## 22.6 失败模式

| 现象 | 原因 | 处置 |
|---|---|---|
| 打开诊断后指标变了 | 诊断改了 tag/Present/等待 | 诊断只读；开关前后 `K_*` 必须一致（允许成本上升） |
| dump 写满磁盘 | 未限帧/未限目录 | 只写 N 帧；目录固定；启动检查剩余空间 |
| OSD 抢焦点/挡画面 | layered window 未置顶/未排除捕获 | `WDA_EXCLUDEFROMCAPTURE` + 不激活窗口 |
| quirks 误改输入 | 默认 apply / 匹配错 | 默认 `log`；逐项回显；CLI 优先 |
| stream_auto 振荡 | 第二控制器与 k 互相补偿 | 默认关；仅 A/B；不改 k/pace |
| `--dyn-mfg` 与 df 同时生效 | 互斥失效 | I9：`k owner` 唯一；启动期拒绝 |
| unlock 后崩溃/花屏 | 字节补丁与 DLL 版本不匹配 | 版本/字节校验；失败不 patch；默认关 |
| 诊断文件污染游戏目录 | 写到 exe 目录而非 dump/ | 统一 `dump/`；部署清单排除 |

## 22.7 验收

- 离线：quirks 匹配/优先级单测；`output_stats` 纯函数单测；OSD 关闭时零开销
  （不创建窗口/定时器）。
- Windows：`--tag-dump`/`--dump-of` 只在开关下产生文件；`--dyn-mfg` 与 df 决策
  同时给出时日志明确“k owner”。
- 真机：默认参数下 `K_*` 与 Track A 对齐；打开诊断不改变 `K_*`（允许成本上升）。

## 22.8 当前状态

- `mgpu_xessmfg` 目前只有 `proto/core/transport/present/metrics/runtime` 与 shim；
  OSD/dump/quirks/解包器尚未迁入。
- 下一步（M10）：先把 `output_stats`、`input_quirks` 做成纯逻辑 + 单测；
  诊断开关按“默认关、只读”接入；`--dyn-mfg`/`--interp-*` 不进入发布树。

> **P7 已落地（2026-12-04）**：`shell/input_quirks.h`（off/log/apply，默认 log，未知 exe 不修正，
> `test_p7_pure`）；`scripts/collect_diagnostics.sh`（脱敏 `<home>/<user>`、默认 20MB 上限、
> 只读打包 tar.gz）；`ini_map` 安全默认 `OSD=0/Dump=0/DumpFrames=0`；
> 全树无 `xefg_dynamic_count|stream_auto|dyn_mfg|df_beat`。
