# 38 · 交接：非 VRR consumer（v4）与代码拆分

> 2026-12-10 收尾。本文供**新对话**继续用：状态 / 已完成 / 待办 / 开关 / 落点，不复述背景。

## 1. 当前状态（已验证）

| 项 | 状态 |
|---|---|
| 游戏侧输入链 | **FG 菜单可用 + 游戏在 FG 态 + 呈现 1X**（strip 插件 + fake SL player + interposer 8 钩子） |
| tag lane | `pub ≈ 30–50/s`（= 渲染率）、`tags ≈ 200–500/s`、`mismatch=0` |
| 相机/jitter/mvScale | 已修（`slSetConstants` 钩子 + `mv_scale = mvecScale × MV 尺寸`） |
| ui-patch | 已喂通（tag lane 保留 `ScalingOutputColor`(P) + `HUDLessColor`(Hs) → `ui_synth` → `kStreamUi` → 消费端 `hud.record` → tag `HUDLESS_COLOR` mode 4） |
| consumer 工作点 | `fsr: k=4 cap=29 in=29 out=116 harv=97% T=fixed`（96e 原参数） |
| 抖动签名 | 修链前后**基本不变**（displaced 4.2% → 4.8%）；见 36 |
| R3 presenter 线程 | 功能通过（零丢帧/干净退出），**无性能收益** ⇒ `MGPU_PF_THREAD=0` |

## 2. 本轮主要落点（文件级）

| 文件 | 改动 |
|---|---|
| `src/producer/sl_arch_win.cpp` | interposer inline hook（MinHook）：`slInit`/`slSetTag`/`slSetTagForFrame`/`slGetFeatureFunction`/`slIsFeatureSupported`/`slIsFeatureLoaded`/`slSetFeatureLoaded`/`slSetConstants`（8 个） |
| `src/shim/sl_proxy_win.cpp` | fake SL player（dummy SetOptions/GetState）、SL tag lane（MV/depth/hudless/colour + 尺寸校验 + 2 个 quirk）、constants 落地（jitter/mvecScale/相机块） |
| `src/shim/dlssg_provider_win.cpp` | `mgpu_sl_fg_publish`（tag lane 发布入口）、publish 按源帧去重、`WriteOutputInterp` 默认 0、`hudless` 流 |
| `include/mgpu/shim/dlssg_sink.h` | `DlssgEvalInput` += `hudless`、`mv_scale_x/y` |
| `src/runtime/vrr_host_win.cpp` | R0 五段 + `PrepSlot` + `Depth1Handoff` + R3 worker；**第 ② 轮**：main 1246→135 行（8 个 `host_init_*` + `host_shutdown`，纯搬家）+ V0（见 39） |
| `docs/rewrite/36` | 抖动/闪烁数据归因 |
| `docs/rewrite/37` | 非 VRR consumer 结论与方案（V0–V3） |

## 3. 待办（按顺序）

> **2026-12-10 第 ② 轮进度**：下面的第 2 条（v4 V0）已完成，且先做了"拆 main 初始化"。
> 详见 [`39_CONSUMER_V4_V0.md`](39_CONSUMER_V4_V0.md)；第 3 条（V1）是下一步。

1. **真机验证本轮两处**（constants + ui-patch）：`8/8 exports`、`synth: pso=…`、`hudless reconstruct (tag HUDLESS_COLOR)`、拖影/UI 闪烁是否好转。
2. ~~**v4 V0**（37 §3）~~ ✅ 已落地（`H = C`、present `sync=1`、关 `pacing_set_flip_anchor`、`VrrPolicy` 退化；
   开关 `MGPU_V4_H_EQ_C` / `MGPU_VRR_PRESENT` / `MGPU_FLIP_ANCHOR` / `MGPU_VRR_POLICY_DRIVE`）
   → **待真机**量"窗口化 vsync 真实抖动"（37 §5 判据，见 39 §4）。
3. ~~v4 V1/V2/V3（37 §3）~~ ✅ 已落地（`vblank_pll.h` + `k_band_vsync.h` 两个纯核，43+64 项单测；
   `MGPU_PACER` / `MGPU_K_BAND_VSYNC` / `MGPU_PF_THREAD` 三个开关，见 39 §2.1–2.3）
   → **待真机**按 [`40_CONSUMER_V4_TEST_PLAN.md`](40_CONSUMER_V4_TEST_PLAN.md) 的 S0→S6 阶梯验收。
4. ~~分文件~~ ✅ 已完成：`vrr_host_win.cpp` 4470 行 → `host_ctx.h` + 9 个 `host_*_win.cpp` + **`consumer_v4_win.cpp`**（v4 入口）/ `vrr_host_win.cpp`（legacy 入口），见 40 §9。
5. 可选：fakerFG 的 XeFG 代码拆除（编译开关先验，收益=减 ~100MB 依赖 + 减钩子）。

## 4. 关键开关（全部可回退，无需回滚二进制）

| env | 默认 | 作用 |
|---|---|---|
| `MGPU_STRIP_DLSSG` | 1 | 剥 `sl.dlss_g` 插件（1X 呈现 + tag 输入） |
| `MGPU_FAKE_SL_PLAYER` | 1 | 自己应答 `slDLSSGSetOptions/GetState`（保住 FG 菜单/状态） |
| `MGPU_SL_TAG_LANE` | 1 | SL tag 输入 lane |
| `MGPU_SL_REQUIRE_HUDLESS` | 0 | `IgnoreTagsWithoutHudlessForFG` |
| `MGPU_SL_IGNORE_EVAL_TAGS` | 0 | `IgnoreValidUntilEvaluateForFG` |
| `MGPU_WRITE_OUTPUT_INTERP` | 0 | keep-alive 插值帧拷贝（双卡/tag lane 下应关） |
| `MGPU_PF_THREAD` | 0 | R3 presenter/worker |
| `MGPU_OWN_CHAIN` | 0（脚本已改） | 游戏侧 XeFG 接管链（理想形态**不要**） |

## 5. 验证脚本（`E:\mgpu_trackb_test`）

```
_r0_build.bat                      # 非交互构建 + ctest + 收集 exe
_r0_run.bat <tag> <secs> [pf] [grid] [follow]     # 96e 参数采 60s
_r0_analyze.py logs/vrr_host_<tag>.log [<log2>]   # 分布 / A-B
_episodes.py  logs/*_p29.csv ...                  # 干净秒 vs 爆发秒
_timeline.py  logs/vrr_host_<tag>                # 逐秒对齐（含 flip/rpp）
_jitter.py    logs/*_p29.csv ...                  # 形状/相关性
```
部署：`cp build/Release/fakerFG.dll` → `bin/` 与游戏目录三份（`dxgi.dll`/`nvngx_dlssg.dll`/`fakerFG.dll`）。
**坑**：别用 `for /r build`（会挑到 `RelWithDebInfo` 的旧 DLL）；`_deploy_once.bat` 已改成只取 Release。

---

## 6. v4 定版（2026-12-10 收口，详见 39 §17）

不设任何 env 时的默认形态就是最终形态（`MGPU_PACER` 已改为默认 0）：

```text
游戏侧 03n_run_game_nocredit.bat : MGPU_CREDIT=0  MGPU_PACE_HEADROOM=0
消费侧 96g_v4_final.bat/默认      : H=C / sync=1 / 无 anchor / 策略不驱动
                                    PACER=0 / FRAME_METER=0 / SW_CPU_PACE=0
                                    FLIP_QUEUE=0 / K_BAND(禁下探) / PF_THREAD=1
```

**实测**：`acc_p90=33346µs`、`in 30.0`、`out 120.0`、`flip 120.0(min 119.3)`、
`rpp p50 1.02~1.03`、`present p50 33.1ms`。

**天花板**：库的 proxy Present 恒阻塞 ≈1 批且偶发多等 1 vblank，而记录/提交必须与它串行
（39 §16）⇒ 每秒 1~4 个重复帧。要 `rpp=1.00` 只能换 FG 后端或等库开放输出纹理。
