# 88 Wuchang 事件总线真机回归结果与修复（2026-12-27）

> 首轮真机（`logs\instwuchang_bus`，120s）：HDR OFF + DLSS SR ON + DLSS FG ON，
> `MGPU_FG_BUS=1` + hot/warm standby + in-proc canvas reset + adopt fence 重建。
> 用户操作含地图传送；现象：地图传送后 consumer 启动异常（热备重拉首帧约 0.57s、
> 日志出现 `[mt] pacing=453ms` / `[host] loop submit=36213753ms` / `[perf] submit=3621393ms`），
> 并要求核对 FG 插值是否正确。

## 1. 日志事实（首轮）

- 会话 1（sid=2071986177）：请求→ACTIVE 2.0s，present_ready +2281ms；pair2/marker 100%。
- 地图传送（约 23.5s）：游戏停止 FG 数据 >450ms（`fakerFG.log` 全程没有 SetOptions(eOff)，
  game FG 逻辑上仍 ON）→ `ProducerSup` 的 `evidence_timeout_ms=450` 触发 off-grace →
  `EvStreamPause reason=1` + `EvFlushHistory`（1X 保活）；10s 后 `MGPU_FG_STANDBY_TEARDOWN_MS=10000`
  到点 → `EvSessionEnd` → 旧 worker graceful exit（frames=1236）。
- 载入结束（约 34.2s）：P 仍在 `kOnQuiet` → 新 sid=2071986178 → S **hot standby 提升**：
  `standby reuse sid=.. pid=25888` + `ACTIVE` 仅 1.7ms；但随后
  `ring reinit after adopt`（shutdown+init 重建 16 槽资源）→ `present_ready +568.5ms`；
  首帧 `[mt] n=1 pacing=453.00ms`、`[host] loop n=1 submit=36213753.27ms`、
  `[perf] 10s submit=3621393.32ms`；之后恢复正常（out_meas 112–120）。
- 插值检查：
  - 传送后 8 次 `4X-VERDICT: TRUE-4X`（k=4），1 次 `EXPECTED-REAL`（self-pair/scene-cut）、
    传送前 3 次 `STATIC-PAIR`（静止/低运动）；`pair2`/`marker` 每窗口 100%；
    `exec stats ok=2760 fail=0`、out_meas 112–120、rpp≈1.00 → **传送后插值恢复正确**。
  - 末尾 1 次 `NOT-4X` 是**诊断误报**：Diag 快照在 k=3 时记录（interp=2，只有 out0/out1 有效，
    out2 是旧批残留），延迟读回时 k 已升到 5；4X 判据却仍拿 3 张输出两两比较。
  - 旧版基线（legacy `instwuchang_auto`）在 k=5 有一次真实 `NOT-4X`（out0/out1/out2 几乎相同）
    → k≥5 的插值是否真正多帧仍需复核（本轮未拿到 k=5 有效样本）。

## 2. 根因与修复（已构建部署）

| # | 问题 | 修复 |
|---|---|---|
| 1 | 传送/载入 >450ms 无 FG 证据被当成 game FG off → 1X；载入 >10s 触发会话 teardown/重建（可见 ~0.5s 重拉） | `ProducerSup::advance`：Suspended 状态下若 `want_fg_` 仍为 true（真实 eOff 会置 false）且 evidence 在 `evidence_timeout_ms` 内恢复 → **同 sid 立即 EvStreamResume+EvFlushHistory**（不等 600ms on_quiet / 不换 worker）。Wuchang bus 脚本把 `MGPU_FG_EVIDENCE_TIMEOUT_MS=1500`、`MGPU_FG_STANDBY_TEARDOWN_MS=20000` 写入 `mgpu_shim.ini`（传送载入 < standby 时直接 Resumed，无首帧重拉）。 |
| 2 | 热备 ACTIVE 后 `ring reinit after adopt` 做完整 `shutdown+init`（重建 16 槽资源）成本高（首帧 568ms 的主因之一） | 新增 `XmConsumer::refresh_fences()`：只按新 `XmControl.fence_forward[]` 重开槽共享 fence 句柄（资源/映射保持）；host 冷 worker 与热备两处 adopt 后路径改为 refresh（失败才回退 shutdown+init），日志 `ring fences refreshed after (producer) adopt ok (…ms)`。 |
| 3 | `[host] loop submit=36e6ms` / `[perf] submit=3.6e6ms`：PF worker 的 `t_prep0/1` 在取到槽后才写，`stage_present` 入口快照到 0 | `stage_present` 在 `take()` 后刷新 `t_prep0/t_prep1`，且 `t_prep1<=0` 时不累计；first ACTIVE 时重置 `loop_sum_* / loop_prev_p0 / t_prep0/t_prep1 / take 统计`。 |
| 4 | 热备 standby 期间每 1ms 也执行 `stage_pacing` | `bus_worker && !host_bus_active()` 门控移到 `stage_pacing` 之前。 |
| 5 | 首帧停顿拆分不清 | first ACTIVE 打印 `[host] first ACTIVE -> ... (pacing=.. attach=.. ring=.. other=.. total=..)`；attach 段 `spare worker: attach done (..ms, handshake ..ms)`。 |
| 6 | `fg_governor` 的 `bus_env_ms` 只读 env，Steam 启动读不到 `mgpu_shim.ini` 调参 | 改为 `mgpu::shimini::cfg_int(name,dflt)`（env > ini > default）；`prod_wuchang_inst.bat` 按 env 写/删 `MGPU_FG_ON_QUIET_MS / MGPU_FG_EVIDENCE_TIMEOUT_MS / MGPU_FG_OFF_GRACE_MS / MGPU_FG_STANDBY_TEARDOWN_MS`。 |
| 7 | 4X 诊断在 k≠4 误判 NOT-4X | `DiagSlotSnap` 记录本批 `k`；`4X-VERDICT` 在 `k!=4` 时输出 `SKIP-K`（并打印 `k=.. interp=..`）；k=4 仍按 TRUE-4X/NOT-4X 判。 |

## 3. 新二进制（已 deploy + preflight OK）

- `fakerFG.dll` = `b3df53dd8a98e87604d405c75650a35c`（游戏 `dxgi.dll`/`fakerFG.dll` 同步）
- `xess_mfg_producer.dll` = `cfc762540449e8ed2128b2ebec86776e`
- `bin\mgpu_vrr_host.exe` = `bc2284fa96f0d8ca45791e76036080a2`

脚本默认（`run_wuchang_bus_inst.bat`）：`MGPU_FG_BUS=1`、`MGPU_BUS_INPROC_RESET=1`、
warm/hot standby=1、hot delay=1500ms、`MGPU_FG_EVIDENCE_TIMEOUT_MS=1500`、`MGPU_FG_STANDBY_TEARDOWN_MS=20000`。

## 4. 复测期望（下一轮 `run_wuchang_bus_inst.bat 120`）

- 地图传送：应看到 `EvStreamPause` → 1X 保活（不再在 10s 时 End）；载入结束 P 打
  `[ev] who=P event=resume_tx ... (evidence)` → W `EvStreamResume` 同 sid 恢复（无 `standby reuse`/无首帧重拉）；
  若载入 >20s 触发 teardown，则热备重拉日志应出现 `ring fences refreshed after adopt ok (..ms)`，
  首帧 `present_ready` 与 `first ACTIVE loop breakdown` 的 `ring=` 应远小于原来的 568ms。
- 插值：k=4 仍 TRUE-4X；k=3/5 打印 `SKIP-K`（不再误报 NOT-4X）；如需确认 k=5，可在自动 k 升到 5 时观察
  `SKIP-K` 的 mad 值或临时固定 k=4 对比。
