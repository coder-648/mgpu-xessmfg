# 83 Wuchang 真机测试准备与部署检查（2026-12-25）

> 本轮只做准备，不启动游戏；用户执行测试。对应 handoff 81 §3.1（Wuchang 真机复测 consumer）。

## 1. 部署检查（实测，全部通过）

游戏目录：`D:\SteamLibrary\steamapps\common\Wuchang Fallen Feathers\Project_Plague\Binaries\Win64`

| 项目 | 部署状态 | md5 / 结果 |
|---|---|---|
| `fakerFG.dll` / `dxgi.dll` | game dir = build/Release = bin | `db51c3f21dfa2049bb532dc8e30489fe` |
| `xess_mfg_producer.dll` | game dir = build/Release = bin | `cbaa5e3c42cc96a4a2ac0beb7e557588` |
| `mgpu_vrr_host.exe` | bin = build/Release（82 冷启动埋点重建版） | `b0a095f0516b5a5e477b45e7e8d5a1b8` |
| shaders | `bin\shaders\*.cso` 与游戏 `shaders\` 21 个 fr_*.cso 全一致；全部 .cso 无差异 | list/cmp 全 OK |
| `fr_codec.cfg` | 游戏目录 | `1` |
| `nvngx_dlssg.dll` | 游戏目录不存在（仅 `.bak_*` / `nvngx_dlssg_real.dll`） | OK（不 shadow 真插件） |
| `mgpu_shim.ini` | 现有 auto 配置：`STRIP_DLSSG=1`、`SL_LOAD_PLUGIN=0`、`OWN_CHAIN=1`、`BORDERLESS_CHAIN=1`、`GAME_FG_IGNORE=0`，无 `XEFG_ACTIVE/DXGI_HOOKS/SL_ARCH` | 每次运行由 prod 脚本重写 |
| 游戏 HDR 配置 | `...\Saved\Config\Windows\GameUserSettings.ini`：`bUseHDRDisplayOutput=False` | HDR OFF 已确认 |
| Steam | `F:\steam\steam.exe` 存在 | OK |
| 运行进程 | 无 `Project_Plague-Win64-Shipping` / `mgpu_vrr_host` / `fr_harness` | OK |
| preflight | `inst_2077_report.py preflight logs\preflight_wuchang_check ...` | **RESULT: OK**（21 cso bad=0） |

注：`logs\instwuchang_auto` 是 06:56 的旧运行（旧二进制、game FG OFF 指示），新 run 会自动 rename 归档为 `instwuchang_auto_old_<TS>`。

## 2. 本轮修的脚本问题

- `run_wuchang_inst.bat` 操作提示从旧文案「HDR 有问题再关 / DLSS FG 保持 OFF」改成：
  - **HDR 必须 OFF**（Wuchang 自实现 HDR + FG 会崩）；
  - **DLSS Super Resolution ON，DLSS Frame Generation ON**（`MGPU_GAME_FG_IGNORE=0`，
    游戏 FG 关时 FgGovernor 不会进 FG，consumer 会一直 `wait ... game_fg=0`）。
- `prod_wuchang_inst.bat` 清理误导注释：`SL_LOAD_PLUGIN=0 + STRIP_DLSSG=1` 是剥离 sl.dlss_g 插件
  （lock_frame Wuchang profile）；测试固定 HDR OFF、game FG ON。
- 脚本已同步：repo `tools/perf/win/` == `E:\mgpu_trackb_test\` == `E:\mgpu_trackb_test\src\tools\perf\win\`。

## 3. 用户执行步骤

1. 双击/运行：`E:\mgpu_trackb_test\run_wuchang_mvdppdma.bat`（默认 `auto`、120 秒）。
2. 脚本 preflight → 写 `mgpu_shim.ini` → 通过 Steam (appid 2277560) 启动 Wuchang。
3. 游戏内：载入存档进入玩法；确认**设置里 HDR OFF**、**DLSS SR ON**、**DLSS Frame Generation ON**；
   保持游戏前台约 10 秒等场景稳定。
4. 回到 bat 窗口按任意键；consumer 启动并自动 focus_wuchang 保持前台，运行 120 秒后输出 summary。
5. 结果位置：
   - `E:\mgpu_trackb_test\logs\instwuchang_auto\summary.txt`
   - `...\prod\xess_mfg_producer.log` / `events_producer.csv` / `mgpu_shim_effective.ini`
   - `...\cons\gamewuchang_consumer.log`

## 4. 成功判据（handoff 81 §3.1）

- preflight `RESULT: OK`；
- prod：`pub>0` 持续增长，无 `no consumer (hb ...` 长窗口（`plan_grace` 10s 覆盖启动）；
- consumer：supervisor spawn worker → ACTIVE；无持续 `stream starve`；
- 生成 `summary.txt`（k/out/pair2/lat 等）；
- 之后再基于本次 logs 做 Wuchang 延迟基线。

若 consumer 日志停在 `[supervisor] wait: ... game_fg=0`：先确认 HDR OFF + DLSS FG ON，再点一下 Wuchang 窗口回前台。

## 5. 补记：2026-12-25 07:26 真机复测「consumer 起不来」根因与修复

- 现象：consumer 实际已 spawn worker epoch=4 并 ACTIVE（1016ms），但 producer `pub=0`，
  全部 record `fail(enc=1)`，consumer 只看到 colour-only → `stream starve -> 1X`、`[wf] skip`。
- 根因：游戏目录**缺少 `fr_codec.hlsl`**（`deploy_wuchang_inst.bat` 只复制了 `shaders\*.cso`
  和 `fr_codec.cfg`）。`fr_ready()` 即使走构建期 CSO 也要求 exe 同目录存在非空
  `fr_codec.hlsl`，否则 `[fr] fr_codec.hlsl not found next to the exe -> codec disabled`
  → 每帧 `fail_enc=1` → `pub=0`。
- 修复：
  1. 把 `bench\fr_codec.hlsl`（md5 `6e5ce38f1674b4e34eec1c431e7ada8c`，与最新 CSO 同批）
     复制到 Wuchang `...\Binaries\Win64\fr_codec.hlsl`；
  2. `deploy_wuchang_inst.bat` 增加复制/备份 `fr_codec.hlsl`；
  3. `inst_2077_report.py preflight` 增加 `fr_codec.hlsl` 检查（缺失直接 FAIL；版本不同 WARN）。
- 重新 preflight：`RESULT: OK`（含 `[OK] fr_codec.hlsl -> game dir md5=6e5ce38f1674`）。
- 下一步：重新运行 `run_wuchang_mvdppdma.bat`；预期的关键日志变为
  `[fr] pso fr_encode... <- build-time CSO`、`pub>0`，consumer 不再 starve。

## 6. 补记：2026-12-25 07:33 真机复测「FGout 花屏 / 帧率不对」根因与修复

- 新现象：`fr_codec.hlsl` 补齐后 `pub>0`、pair2 100%、colour/MV/DP decodePacked 全 OK，但
  肉眼 FGout 花屏、帧率约 50–60（应为 in×k≈100+）。
- 日志证据：
  1. `present_trace.csv` 显示 Wuchang 每游戏帧有 **两次并发 `Present`**（两行 `before_us`
     相差 ~3µs，`after_us` 差 <1ms；`dxgi: present took ... gap 0ms`）。
  2. producer 每帧产生 **两条 publication**：`xm_tx_colour_win.cpp` 的完整 FG 记录 ~46/s
     + `xm_producer_win.cpp` present-hook 的 `colour_only` ~46/s（`metrics pub` 的重复行 ~93/s）。
  3. consumer 随机取到 colour-only → `colour-only -> FG batch` 边沿 165 次、`prev invalidated`
     166 次、`self-pair` 174 次；`REAL-ONLY` 167 次 vs `FG batch` 165 次（几乎逐帧 1X↔FG 切换），
     所以 k=2 插值被不断打断，`in≈50 / out_decl≈100 / out_meas≈50–60 / rpp≈2`。
  4. consumer 颜色空间仍是 `colour mode=1 (HDR10 PQ)`（按 HDR 显示器自动判定）；但 Wuchang
     HDR OFF 下游戏 swapchain 默认是 **SDR（G22/P709）**，`stream direct sink` 把 SDR R10
     字节直接按 PQ 显示 → 颜色也异常。
- 修复：
  1. producer `stream_colour_present_hook`：同帧去重 —— 距上一次真实 publication
     `g_last_pub_ms` < 3ms 时不再补发 colour-only（Wuchang 第二拍 Present 不再产生
     `kFrameColourOnly`），仅保留完整 FG 发布 / 600ms quiet 的 1X 回退。
  2. producer `api_set_game_fg`：`g_game_fg`/`fg_enabled` 只在真正状态切换时更新；避免 UE5
     每帧重复 `SetOptions(eOff)` 反复清零 30 帧 record 宽限（record x30 循环）。
  3. consumer `cons_wuchang.bat`：默认 `MGPU_V2_COLOUR_MODE=2`（SDR sRGB，对应 Wuchang HDR
     OFF 的 G22/P709 输出链；外部 env 仍可覆盖；以后若测 HDR 再设 1）。
  4. 重新构建/部署 `xess_mfg_producer.dll`：`a24962041038870c906abb98f550d248`
     （build/Release = bin = 游戏目录），preflight 已复核。
- 下一步：再跑 `run_wuchang_mvdppdma.bat`（HDR OFF + DLSS FG ON），预期：
  - 每秒仅完整 FG publication（`[fr] encodePacked/encodeColourPacked` + `pub>0`），
    colour_only≈0；
  - consumer 不再大量 `colour-only -> FG batch` / `self-pair`，输出恢复到 k×in（约 100+），
    画面颜色按 SDR 正常显示。

## 7. 补记：Win+Tab 切出/切回花屏根因与修复（2026-12-25 07:47 真机复测）

- 现象：正常插值已恢复（k=4、out 120），但 **Win+Tab 切出/切回瞬间花屏**。
- 日志证据：
  - producer 在 `MGPU_COLOUR_PACKED=1 + DMA=1` 下，正常 full 帧走
    `fr_encode_colour_packed` / `encodeColourPacked`；consumer 固定
    `fr_decode_colour_packed`（log `decodeColourPacked`）。
  - Win+Tab 失焦 → UE `SetOptions(eOff)` → 300ms quiet / 短时 1X → producer 的
    `stream_colour_present_hook` **colour-only 分支**仍用旧
    `fr_encode_colour_direct`（**非 packed** 固定 stride）。
  - producer 日志 `[fr] encodeColourDirect` 只在 Win+Tab/quiet 时刻出现
    （50442734 / 50456921 / 50456968，正对 XamlExplorer/Win+Tab 事件 50457140/50458156）；
    consumer 同时一直按 packed 解码 ⇒ **把非 packed 像素当 packed header 解析 → 花屏**。
- 修复：`stream_colour_present_hook` colour-only 分支改成与 full 帧同线格式：
  - `fr_colour_packed_ready(g_dev)` 为真时：本地 staging（每 PMR 槽一份）
    `fr_encode_colour_packed(..., zero16, nullptr)` → `CopyBufferRegion` 整槽到共享颜色槽；
  - 未开 packed 的组合才保留 `fr_encode_colour_direct`（consumer 同样走非 packed decode）。
  - 新增 `colour_only_packed_stage()`（`xm_producer_win.cpp`）。
- 重新构建部署 `xess_mfg_producer.dll`：`9ee954ebe7740c9cdeea49dc71ac2577`（见下条 md5 复核），
  build/Release = bin = 游戏目录；preflight OK。
- 下一次 Win+Tab 复测预期：producer 在 quiet/1X 阶段出现 `[fr] encodeColourPacked`（不再是
  `encodeColourDirect`），consumer 无花屏；`colour-only -> FG batch` 的 `self-pair` 仍会
  保守出现 1 批（scene-cut 语义），随后恢复 k×in。





## 8. Wuchang 真机基线结果（2026-12-25 07:55–08:02，`logs/instwuchang_auto`）

配置：`fakerFG.dll`=`db51c3f21dfa2049bb532dc8e30489fe`，`xess_mfg_producer.dll`=`9ee954ebe7740c9cdeea49dc71ac2577`，
`mgpu_vrr_host.exe`=`b0a095f0516b5a5e477b45e7e8d5a1b8`，`MGPU_V2_COLOUR_MODE=2`（SDR sRGB）、HDR OFF、DLSS SR ON、DLSS FG ON。
consumer 会话 278.3s（266 个 1s 窗口），`spawn worker` 3 次（epoch 4/6/8，末尾 epoch8 由 Ctrl-C 结束 rc=0xC000013A）。

### 8.1 稳态（结论：达标）
- 输出：`out_meas` 中位 **120.0Hz**（显示 120Hz 封顶），`rpp` 中位 1.00、mean 1.02；`in` 中位 30.0fps（9–41.3 波动）。
- k：`{4:145, 3:59, 5:37, 6:28}` 窗口（in=30 → k=4；in≈40 → k=3；in≈20 → k=5/6，受 120Hz 上限约束）。
- 配对：`pair2` 269/269 窗口 **100.00%**（门槛 ≥99.80%），`skipped=0`、`v4late=0`、`force_off=0`；
  `perf_consumer.csv` 三个 worker 段 `starve=0 drainfail=0 pairmiss=0`，`out` 中位 117.8/119.0/119.8。
- 4X 采样 28 次：TRUE-4X 20、STATIC-PAIR 7（静止画面）、NOT-4X 1（k=5 过渡窗口，`out0!=out1:0 out1!=out2:0 out0!=real:1`，随后恢复）。
- producer：`pub` 中位 29.6/s、`frames` 60.7/s（每帧 2 次 Present，去重生效）、`work_p50` 33.1ms、
  `enc_wall≈0.51ms`，全程 `skip_total=1`、`drops/overruns/no_slot/drop_oldest` 全 0；
  颜色线 **只出现 `encodeColourPacked`**、0 次 `encodeColourDirect`（Win+Tab 花屏修复确认生效）。
- 延迟（`[lat]` 269 窗口）：`wgc_cap` mean 14.9 / p50 14.2 / p95 23.7ms；
  `real_at_present` mean 65.8 / p50 63.5 / p95 105.6ms（窗口 mean），窗口 max 均 85.9 / p95 141ms。

### 8.2 过渡与残余问题
1. **两次硬重启空档**（最大观感缺口）：`t≈100.5→107.5s`（gap 7.05s）与 `t≈194.1→198.1s`（gap 3.92s）。
   起因 `1X: fg_enabled=0 -> FG off (gate=1 stale=0 real_age=1703ms / 188ms) -> exit 43` → `spawn worker` 新 epoch。
   Wuchang 失焦/菜单会 `SetOptions(eOff)`，超过软重启宽限即走硬重启；7s 空档里包含退出/teardown/冷启动全链。
   → make-before-break + warm standby + epoch 合并的首要目标。
2. **colour-only ↔ FG 边沿过多**：`colour-only -> FG batch (prev invalidated + scene-cut)` **30 次**，
   `prev invalidated` 66 次、`self-pair` 51 次、`1X present` 45×REAL-ONLY vs 42×FG batch。
   每次边沿丢 1 批插值（保守 scene-cut），是 k×in 掉到 1×in 的主要来源；
   13/266 窗口 `out_meas<100`（4.9%），全部落在启动/starve/重启/末尾过渡。
3. **starve 段落**：7 次，恢复时长 141/156/657/156/234/375ms（最后一次未恢复即 FG off）。
4. **k 频繁切换**：`k_ceil_request` 17 次/278s（3↔4 为主，跟 in 30↔40fps 波动），
   `k_ceil_state freeze reason=lifecycle` 在过渡段合并 33 个窗口（band 116–120）。
5. 次要：`hud=3840x2160` 而 `mv/dp=2558x1439`，depth `2558x1439/2560x1440` 尺寸略差；
   `[own] take` 偶发 max 25.9ms；`pf miss=362`（当前不死锁，仅观察）。

