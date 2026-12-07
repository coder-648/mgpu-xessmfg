# third_party/ —— 外部第三方依赖（非本工程实现）

> **本工程的功能组件目标上是自有实现（重写）**；但当前 `producer/faker_fg/` 仍有旧仓副本
> （P0-4 待清理，见 `docs/rewrite/07_COMPONENT_INDEX.md` 7.6），不能对外声称已全部自有。
> 这里只放**无法/不应自行实现的外部库与契约**。

| 目录 | 内容 | 归属 |
|---|---|---|
| `mgpu_shared/` | 跨进程共享协议 `mgpu_shared.h`（`DfSync`/`DfPaceClock` 等） | **vendored 验证版契约（与旧仓同 md5；仅 Track A 兼容，不是自有代码）** |
| `xess/inc`, `xess/bin` | Intel XeSS / XeLL 头与运行期 DLL（`libxess_fg.dll`/`libxell.dll`/`libxess.dll`） | Intel 第三方 |
| `streamline/include` | NVIDIA Streamline 头 | NVIDIA 第三方 |
| `ffx/` | AMD FSR/FFX 头 | AMD 第三方 |
| `dlss/include` | NVIDIA DLSS-G 头 | NVIDIA 第三方 |
| `minhook/` | MinHook（通用 hook 库） | 第三方（TsudaKageyu） |

## 边界约定
- **可复用**：以上第三方库与其头；`mgpu_shared.h` 作为双方 ABI 契约（我们只能消费/遵守，不重定义布局）。
- **必须自有重写**（不放在这里，放 `src/`、`include/mgpu/`）：
  DLSS-G/Streamline/XeLL 垫片、XeSS-FG 后端接线、所有 HLSL shader、WGC 抓取、呈现、生产者/消费者、
  指标与限帧/时态控制核。
- 更新第三方：整目录替换并同步本表；原许可随各自目录（见根 `NOTICE`/`LICENSE`）。
