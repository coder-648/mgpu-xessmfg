# 46 生产端指标与测试判据（2026-12-12）

> 目的：给"接下来做测试"提供**可解析**的数据，并给出"数据达标 → 生产端落地形态"的判据。
> 全部指标由 `xm_producer_win.cpp` 每 **1 Hz** 打一行 `metrics:`（固定顺序 key=value），
> 写入同一份 `xess_mfg_producer.log`（每条日志都带 `[uptime_ms]` 前缀）。

## 1. 一行长这样

```text
[123456] metrics: frames=120 pub=118 skip(pending=0 dev=0 layout=0 slot=0 credit=1 ring=0 meta=1)
 data(bb=120 mv=120 dp=120 h=118 hmiss=0 hstale_use=0 hstale_drop=0)
 path(rsp=0 fuseenc=0 hdown=118 hfused=0 hcodec=0 mk_ok=0 mk_skip=0)
 fail(unsup=0 enc=0 rsp_init=0 dma=0 fmt=0)
 wait(slot_sum=0 slot_max=0 dma_sum=312 dma_max=210)
 cpu(rec_avg=118 sub_avg=42 tot_avg=340 tot_max=1900)
 bytes(b_mv=3932160 b_dp=3932160 b_h=3317760)
```

## 2. 字段含义（窗口 = 上一次打印之后的 1 s）

| 段 | 键 | 含义 | 读法 |
|---|---|---|---|
| 帧 | `frames` | 进入 `api_present` 的次数（含早退） | 应 ≈ 游戏 fps |
| | `pub` | 真正发布了槽的帧 | 与 `frames` 的差 = 丢弃原因之和 |
| skip | `pending` | 没有待发布数据（on_record 没跑/被门控） | 稳态应 0 |
| | `dev` | 设备/共享页未就绪 | 启动阶段出现正常 |
| | `layout` | 正在重建布局（分辨率/档位切换） | 只在切换瞬间 |
| | `slot` | 没有可复用槽 | 稳态应 0（出现=消费端太慢） |
| | `credit` | 被 credit 闸门挡掉 | 与消费端节奏有关 |
| | `ring` | **本环槽上次提交 50 ms 未完成**（P1 之后应恒 0） | >0 说明队列被钉住 |
| | `meta` | 只有元数据、没有数据帧（mode 0 / credit 抑制） | 诊断模式才会多 |
| data | `bb/mv/dp/h` | 本帧拿到 backbuffer / MV / depth / HUDless 的帧数 | 缺哪个一眼看出 |
| | `hmiss` | 本帧没有 H（游戏没给） | 长期 >0 ⇒ UI 分离不可用 |
| | `hstale_use` / `hstale_drop` | 兜底 H 被采用 / 被丢弃（超 50 ms 或几何不符） | 应该是 `0/0`；`>0` 说明两条 record 车道不一致 |
| path | `rsp` | 走了 resample 中间纹理（P3 关闭时） | 与 `fuseenc` 互斥 |
| | `fuseenc` | 编码器直接采大图（P3 开启） | 开启后应 ≈ `pub` |
| | `hdown` | H 走了 `hudless_down`（P2 关闭时） | 与 `hfused` 互斥 |
| | `hfused` | H 已是目标几何、直接拷进槽（P2 开启） | 开启后应 ≈ `pub` |
| | `hcodec` | H 走了稀疏码流（`MGPU_H_MODE=0` 的旧路径） | 默认 0 |
| | `mk_ok` / `mk_skip` | marker 盖章成功/跳过 | 默认关（`MGPU_MARKER=0`）时全是 skip |
| fail | `unsup` | `declare_unsupported()` 次数（码流不可用） | >0 = 链路停发，必须查 |
| | `enc` | 编码失败 | 应为 0 |
| | `rsp_init` | `MvDepthUpscale::init` 失败（会 2 s 重试） | 应为 0 |
| | `dma` | DMA 提交失败（回退 3D 队列） | 应为 0 |
| | `fmt` | 格式不支持（MV/depth 宽格式等） | 特定标题才会 >0 |
| wait | `slot_sum/max` | Present 里等**本环槽**上次提交的耗时（µs） | P1 目标：`max < 200 µs` |
| | `dma_sum/max` | 等本槽 DMA 完成的耗时（µs） | 同上 |
| lim | `lim_calls` / `lim_engage` | 调限帧器 / 真的在限帧的帧数 | **真回压**的证据（47 §4） |
| | `lim_waits` / `lim_wait_sum` / `lim_wait_max` | 真的等了的帧数 / 总时长 / 单次最大（µs） | `lim_wait_max ≥ 8000` ⇒ 游戏被钉在网格上 |
| | `lim_lk` | 限帧器看到的 `pace.k` | 应与消费端决策 k 一致 |
| cpu | `rec_avg` | allocator Reset → list Close（所有 barrier+dispatch 的记录成本） | 4K k=4 期望 < 200 µs |
| | `sub_avg` | `ExecuteCommandLists` + Signal | 期望 < 100 µs |
| | `tot_avg/max` | 整个 `api_present` 的 CPU 时长 | `max` 是 hitch 的直接证据 |
| bytes | `mv/dp/h` | **槽**字节数（布局值，非本帧实际内容） | 4K coarse：mv/dp ≈ 3.7 MB，H(div2) ≈ 8.3 MB |

## 3. 解析（**已提供脚本**，也可嵌进 `_scenario_report.ps1`）

```bash
# 纯文本日志 → CSV + 汇总 + 按 46 §4 判 PASS/FAIL（退出码 0/1）
python3 mgpu_xessmfg/scripts/parse_producer_metrics.py <producer.log>
python3 mgpu_xessmfg/scripts/parse_producer_metrics.py <producer.log> --csv scenarios_prod.csv
python3 mgpu_xessmfg/scripts/parse_producer_metrics.py <producer.log> --check
```

脚本按 `key=value` 抽取（与嵌套/顺序无关），列顺序固定为
`ms,frames,pub,pending,dev,layout,slot,credit,ring,meta,bb,mv,dp,h,hmiss,hstale_use,hstale_drop,rsp,fuseenc,hdown,hfused,hcodec,mk_ok,mk_skip,unsup,enc,rsp_init,dma,fmt,slot_sum,slot_max,dma_sum,dma_max,rec_avg,sub_avg,tot_avg,tot_max,b_mv,b_dp,b_h`。
`--check` 的口径：`(pub+credit)/frames ≥ 0.98`（credit 是预期限速，算"已解释"）、
`slot_max ≤ 200`、`dma_max ≤ 500`、`tot_max ≤ 3000`、`hstale_drop ≤ 2`、`fail* 之和 = 0`。

也可以用 PowerShell 内联（同一行的 `key=value` 都能抓，注意只用带后缀的键避免 `slot` 撞名）：

```powershell
$line = Select-String -Path $log -Pattern 'metrics: ' | Select-Object -Last 1
$m = @{}
foreach ($kv in ($line.Line -split '\s+')) {
  if ($kv -match '^(?<k>[a-z_]+)=(?<v>\d+)$') { $m[$Matches.k] = [int64]$Matches.v }
}
"{0},{1},{2}" -f $m['pub'], $m['slot_max'], $m['tot_max']
```

## 4. 测试矩阵与"达标"阈值

每组跑 ≥ 60 s（`97_scenario.bat <preset> <k> 60 90`），记录 host 侧 `exec/rpp` 与
producer 侧 `metrics`：

| 组 | 环境 | 通过条件 |
|---|---|---|
| A 基线 | 默认（`MGPU_H_FUSED` / `MGPU_FUSE_ENC` 均 0） | `pub ≈ frames`；`skip(*)` 全 0（除启动）；`ring=0`；`hdown ≈ pub`；host `rpp` 0.98–1.02 |
| B P1 | 同 A | `slot_max < 200 µs`、`dma_max < 500 µs`、`tot_max < 3000 µs` |
| C P2 | `MGPU_H_FUSED=1` | `hfused ≈ pub`、`hdown = 0`、`hmiss/hstale` 不增长；**in-frame 省 25 MB** ⇒ host 渲染卡侧帧时间不升、`exec` 不升；观感与 A 一致 |
| D P3 | `MGPU_FUSE_ENC=1`（且不设 `MGPU_MV_PICK`） | `fuseenc ≈ pub`、`rsp = 0`；`exec` 略降或持平；MV 画质与 A 一致 |
| E 组合 | `MGPU_H_FUSED=1` + `MGPU_FUSE_ENC=1` | A–D 的判据同时成立 |
| F 异常 | 拔掉消费端 / 切分辨率 / 全屏菜单 | `ring` 仍=0（P1 的意义）、`unsup` 不增长、`hstale` 只短暂 >0 |

> **达标线**（写死在这里，避免事后找理由）：
> `pub/frames ≥ 0.98`、`slot_max < 200 µs`、`tot_max < 3000 µs`、
> `fail(unsup/enc/rsp/dma) = 0`、`hstale = 0/0`（切换瞬间允许 ≤2）。

## 5. 数据达标后：生产端的"落地形态"

数据通过后按下面的顺序收敛（每步都可单独回退）：

1. **默认值定版**：`MGPU_H_FUSED=1`、`MGPU_FUSE_ENC=1`（若 D 组画质一致）写进默认值
   （`env_bool(..., true)` 与 `h_fused_enabled()` 的默认 true），并把两个 env 保留为**关闭开关**。
2. **删掉被取代的路径**：
   - `record_h_down` + `hudless_down.hlsl`：P2 打开后只剩"几何不符"的兜底，保留但标注 *fallback only*；
   - `g_rsp`（`MvDepthUpscale`）在 P3 打开后只服务"纹理槽/非码流"降级，保留但不再进主路径；
   - `MGPU_H_MODE=0` 的 legacy patch（`record_patch_on_title_list` + `synth_patch`）**整段移除**，
     只留文档里的历史说明（它是唯一还在帧内的 GPU 工作）。
3. **默认关/删的诊断**：`diag_src_block`（一次性）、`trace mv blk`、`sum:` 行可保留
   （1/240 帧，成本可忽略）；`metrics:` 行**保留**（测试与回归都靠它）。
4. **协议/文档收口**：把 `43_FLOW_AUDIT.md` §27–§29 的结论合并成"最终形态"一节，
   并在 `44_PRODUCER_DATA_PATH.md` 的表里把"帧内"列最终只剩 `marker`。
5. **回归**：落地形态下再跑一遍 §4 的 A/E/F 三组，`metrics` 与定版前一致即收工。

## 6. 已知缺口（不影响本轮测试）

- **support 覆盖率**（H' 支撑域占比）需要 GPU 回读，`44 §4.2` 给了方案但未实现；
  当前只能用"全屏菜单时目视是否整帧变软"来判。
- `metrics` 的 `cpu_*` 是纯 CPU 侧时间，不含 GPU 执行时间——GPU 侧看 host 的
  `[own] gpu: exec` / `present p50/p99`。
