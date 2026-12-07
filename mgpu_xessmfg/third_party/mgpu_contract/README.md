# third_party/mgpu_contract —— ABI 契约头（不是实现）

本目录只放**跨模块 ABI 契约**，不含任何生产者/注入实现代码。P0-4 把
`producer/faker_fg/` 的 25 个旧仓副本清掉后，只保留这两个头并迁到这里。

| 文件 | 来源 | 许可 / 可用性 | 用途 |
|---|---|---|---|
| `mgpu_fg_api.h` | 验证版 `dynamic_frame/faker_fg/mgpu_fg_api.h`（逐字节相同，md5 `22ebe296…`） | 本工程自研验证版的对外契约，随本工程发布；仅作 ABI，不改实现 | fakerFG.dll ⇄ xess_mfg_producer.dll 的 `MgpuFgFrame` 记录与 `MgpuFgApi` 表 |
| `mgpu_producer_api.h` | 本工程新写（md5 `b810406e…`） | 本工程原创 | fakerFG 加载 producer 的 `MgpuProducerGetApi` / `start` / `present` 等 |

## 规则

1. **只读契约**：这两个头只允许“追加字段 + 升版本”，不得在此写实现。
2. **禁止回填实现**：fakerFG 的注入/记录实现必须来自 `src/shim`、`src/runtime`
   的自有代码；不得再把旧仓 `.cpp/.hlsl` 复制回来（`scripts/check_old_copies.sh` 会拦）。
3. **include 路径**：`#include "mgpu_contract/mgpu_fg_api.h"`，由
   `third_party/CMakeLists.txt` 的 `mgpu_ext` 暴露 `third_party/` 根目录。
4. 老仓 `fakerFG.def` 不在此保留：导出统一用自有代码的 `__declspec(dllexport)`；
   若后续需要按名字转发导出，重新写一份自有 `.def`，不要复制旧仓。

## 相关任务

- `06_EXECUTION_PLAN.md` **P0-4**（清理副本 / 迁移 ABI 头）
- `06_EXECUTION_PLAN.md` **P1-2**（fakerFG `LoadLibrary` + `api_start`）
- `07_COMPONENT_INDEX.md` **7.6**（旧源码副本清单）
