# 为 A 卡（AMD RDNA2/RDNA3）单独加速 XeMFG 模型：可行路线与实施计划

> 前提事实（已实测）：AMD RX 6750 GRE 在 k=4/coarse 下是 **23.3 ms**，120 Hz 的 k=4 预算 ≈32 ms
> ⇒ **当前已经够用**。本文件讨论的是"再榨出余量"，用于 k=6、fine(100%) MV、或更高分辨率/更高刷新。

## 0. 为什么 A 卡慢：不是数据、不是配置

- 同一份 dump 喂两张卡：3080 Ti k=4/100% = **8.3 ms**，AMD = **24.5 ms**（3×）；
- 把 MV 清零/放大 4 倍/depth 抹平，AMD 的耗时不变（±1 ms）⇒ **与 DLSS-G 数据内容无关**；
- 结论：差在**算力**——MFG-Unlocker 的加速路径是"int8 层跑 CUDA 张量核心（`mma.sync` s8）"，
  这条路 AMD 不可用；AMD 只能走 Intel 的通用 DXIL（`MFG-Unlocker/docs/xemfg.md:133-140`
  "Other GPUs … run as before"）。

## 1. 三条可选路线（按代价排序）

| # | 路线 | 收益（估） | 代价 | 适用 |
|---|---|---|---|---|
| R0 | 调参：k / coarse / 避免重复 resize | 5%（已验证） | 0 | 立刻 |
| **R1** | **DXIL 层的 drop-in 替换**（RDNA2 用 `dot4add_i8packed` = `v_dot4_i32_i8`/SDOT） | 1.4–2.0×（conv 部分） | 中（要写 16 个 kernel + 逐层等价验证） | RDNA1+ 全部 |
| R2 | **RDNA3+ 矩阵核心**（`v_mfma_f32_*_i8`，DXIL SM 6.6 WaveMatrix / cooperative matrix） | 2–3× | 中高（要 SM6.6 工具链 + 不同 tile） | RX 7000/9000 |

> R1 就是 MFG-Unlocker 那条路的"DXIL 版"：他们用 CUDA，我们用 DXIL，二者都靠"替换每层的实现，
> 但保持 Intel 的 root signature 与输出语义"。

## 2. R1 的关键：我们有现成的挂载点

`mgpu_xessmfg/include/mgpu/fg/xefg_mfg/port/shader_port.h:103-111` 已经是"按 **native sha256 + 字节数**
匹配 → 用我们的 DXIL 覆盖 Intel 的程序字节"：

```cpp
for (const auto& r : replacements) {
    if (r.nativeBytes != decoded.size() || r.nativeHash != hash) continue;
    ... memcpy(Intel 的输出缓冲, r.bytes.data(), r.bytes.size());   // ★ 这里就是替换点
}
```

⇒ **不需要 hook Dispatch、不需要 CUDA 式 runtime 发射**：只要提供"同样是 compute shader、
同样 root signature、同样线程组几何"的 DXIL，库自己会用它，行为与 ShaderPort 现在替换那 5 个程序完全一样。

约束（必须满足，否则会画错/崩）：

1. **root signature 相同**：MFG-Unlocker 的实测记录（`source/native/xess/cuda/cuda_layers.h:14-17`）是
   `param0 = table(t0,[t4,]u0)`、`param1 = table(t1,t2,t3)`、`param2 = root constants b0`；
2. **线程组几何相同**：Intel 每个 group 覆盖 `intelW × intelH` 个输出位置、`Dispatch.z = groupsZ`
   （他们把这几个数抄进了表：`intelW,intelH,groupsZ`）。drop-in 不能改 Dispatch，所以**必须按 Intel 的几何**写，
   而不是按自己的 tile 写（他们能自定义 tile 是因为他们**接管了 Dispatch**）；
3. **输出逐字节相同**：int8 权重直读 Intel 的 buffer（不重打包）、per-channel scale、clamp/激活语义都要复刻；
   MFG-Unlocker 的判据是 `tests/xess_cuda` 里 **byte-identical**。

## 3. 实施步骤（建议按此顺序，每步都有硬门槛）

### P0 现状画像（1–2 天，零风险）

1. 用 **RGP（Radeon GPU Profiler）** 抓一次 `mgpu_xefg_bench --k 4 --sizes 100` 的批次；
2. 看三件事：① 各 dispatch 的耗时占比（conv 是否 ~70%）；② 现有 DXIL 是否**已经**用了 `SDOT`
   （若已用，R1 的收益只能来自 tiling/occupancy，预期降到 1.2–1.4×）；③ LDS/occupancy 是否被 int8 读放大拖累；
3. 把 profile 结论写回本文件（决定做不做 R1）。

### P1 层表重建（1 天）

- MFG-Unlocker 的表是按 **libxess_fg 3.0.2** 的 DXIL sha256 建的；我们是 **1.3.1.78**，hash 必然不同；
- 我们已经有现成的抓取点：`[xefg-mfg] shader_native_lookup "key":…,"sha256":…,"bytes":…`（`shader_port.h:100`）；
  跑一次 bench 即可拿到 54 个程序各自的 sha256+大小；
- 与 MFG-Unlocker 表按 **大小 + root constant 掩码 + `intelW/H`** 对齐（hash 不同但几何同构），
  得到"我们的 16 层"清单；写入 `port/amd_layers.h`（字段照抄 `cuda_layers.h`：sha256 / intelW / intelH / groupsZ / constants / bytes）。

### P2 单层验证（2–3 天，决定成败）

1. 选**耗时最大的一层**（P0 给出）写 HLSL：
   - 输入 `t0..t4` 纹理 + `t1/t2/t3` 权重/scale + `b0` 常量；
   - `dot4add_i8packed`（`cs_6_4`）按 4 个 int8 一组做 MAC，`int` 累加；
   - 输出位置严格按 `intelW/H`、`GroupID` 映射（不得多写/少写）；
2. `dxc -T cs_6_4 -enable-16bit-types` 编译，塞进 `replacements`（native sha256 = Intel 那层的 hash）；
3. **等价性**：沙盒加 `--layer-dump <sha256>`：同帧跑两次（替换前/后），把该层输出纹理回读逐字节比较；
4. **性能**：RGP 对比该层前后耗时（≥1.5× 才继续）。

### P3 铺开 + 回归（3–5 天）

- 剩余 15 层按同一模板铺开；每层都要过 P2 的等价性；
- 回归：`mgpu_xefg_bench` 的 `4X-VERDICT(DISTINCT)` + `ORDER(TEMPORAL-OK)` 必须与替换前一致；
  端到端 exec 在 k=4/100% 上从 24.5 ms 目标 **≤18 ms**；
- 用 env 开关灰度（如 `MGPU_AMD_ACCEL=1`），默认关。

### P4（可选）RDNA3+ 矩阵核心

- RX 7000/9000 上改用 `v_mfma` 对应的 DXIL（SM 6.6 WaveMatrix 或 cooperative matrix），
  tile 可按 16×16×32 设计（对应他们的 `m16n8k32`）；
- RX 6000（RDNA2）没有矩阵核心，留在 R1。

## 4. 风险与边界

| 风险 | 说明 | 缓解 |
|---|---|---|
| 版本脆弱 | sha256 随 `libxess_fg` 升级而变 | 按 size+constants 双匹配（他们就是这么做的），并提供"不匹配就跳过" |
| 语义差异 | int8 量化/scale/clamp 写错 ⇒ 画质崩或闪烁 | 逐层 byte-identical + 端到端 `TEMPORAL-OK` |
| 几何写错 | drop-in 不能改 Dispatch，多写会踩别人的输出 | 严格按 `intelW/H`、`limitW/limitH` 裁剪 |
| 收益不确定 | 若 Intel 已用 SDOT，R1 只有 1.2–1.4× | P0 先看 RGP，不达标就不做 |
| 合规 | 逆向 Intel 模型属灰色地带（MFG-Unlocker 已在做） | 保持"本地替换、不重分发 Intel 权重" |

## 5. 更便宜的替代（先做完再说）

1. **k=4 + coarse**（已验证 AMD 23.3 ms，比 100% 还快 5%）；
2. 若要 fine(100%)：AMD 24.5 ms，仍在 32 ms 预算内 —— **其实不需要 kernel 优化**；
3. 沙盒里有一条几乎零成本的可疑项值得探一下：`dlssg_for_sm86` 的
   `[XeSSFG] FlowResolution = Coarse/Middle/Fine`（内部码 `0x410/0x408/0x208`，
   4K coarse 每帧省 0.45–0.52 ms）。那是**他们自建 runner** 的参数，公开 API 没有；
   但可以 grep `libxess_fg` 的常量区看这些码是否作为模型配置存在 —— 若有，就是个免费的旋钮。

## 6. 结论

- **现在**：AMD 已经能跑 k=4/coarse（23.3 ms / 32 ms 预算），不需要动 kernel；
- **想开 k=6 或 fine**：先做 P0（RGP）；若 conv 占比大且未用 SDOT，按 R1 做 **DXIL drop-in 替换**
  （挂载点已存在、验证工具已有），预期 k=4/100% 从 24.5 → 16–18 ms；
- **RX 7000/9000** 才值得上 R2（矩阵核心），RX 6000 只到 R1。
