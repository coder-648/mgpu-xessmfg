# third_party/NOTICE —— 许可与可用性清单（P0-5）

本目录只放**外部第三方库**与**本工程的 vendored 契约**；`mgpu_xessmfg/` 自有代码见
`src/`、`include/`、`tools/`。发布前必须逐项确认下表。

| 路径 | 类型 | 来源 | 许可/可用性 | 备注 |
|---|---|---|---|---|
| `xess/`（`inc` 头 + `bin` 运行时） | 外部二进制/头 | Intel XeSS / XeLL 发布包 | 按 Intel 许可随包分发，不得修改 | 部署时复制 `libxess_fg/libxell` 到 `<game>\fakerFG\` |
| `streamline/include` | 外部头 | NVIDIA Streamline SDK | 按 SDK 许可使用 | 只编译期依赖 |
| `ffx/` | 外部头 | AMD FidelityFX | 按 MIT/AMD 许可使用 | 只编译期依赖 |
| `dlss/include` | 外部头 | NVIDIA DLSS SDK | 按 SDK 许可使用 | 只编译期依赖 |
| `minhook/` | 外部源码（vendored） | MinHook（BSD 2-Clause） | 可编译进产物，保留版权头 | `mgpu_minhook` 目标 |
| `nlohmann/` | 外部头 | JSON for Modern C++（MIT） | 可编译进产物 | 当前未使用 |
| `mgpu_shared/mgpu_shared.h` | **vendored 验证版协议契约** | 本工程验证版（与旧仓同 md5） | 仅 Track A 兼容与离线测试；**不是自有代码** | Track B 用 `xm_protocol.h` |
| `mgpu_contract/mgpu_fg_api.h` | **vendored ABI 契约** | 验证版 `fakerFG` 头（md5 `22ebe296…`） | 本工程自研验证版的对外契约；只作 ABI | 同 `mgpu_contract/README.md` |
| `mgpu_contract/mgpu_producer_api.h` | 自有 ABI 契约 | 本工程原创 | 随本工程发布 | — |

规则：

1. 发布树里**不得**出现来源不明/许可不明文件；新增第三方必须在此登记。
2. 旧仓（`lock_frame` / `dynamic_frame`）源码**不得**复制进本树；门禁
   `scripts/check_old_copies.sh`（G0）。
3. 历史遗留的 `xefg_dynamic_count.h` / `xefg_unlock.h` **不在本树**；如将来需要，
   必须先在 04/07 立项并登记许可。
4. 本清单与 `06` 的 **P0-5**、`07` 的 7.4 表格保持一致。
