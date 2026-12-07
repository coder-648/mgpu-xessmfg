# 21 外壳：UI / 安装 / 配置（Shell）

## 21.1 职责与边界

产品外壳：选游戏窗口/exe、每游戏配置（profile）、把组件安装/还原进游戏目录、
写 `fakerFG.ini`、启动/停止消费进程、显示实时统计与日志。
**不参与**数据面与控制；但它是用户唯一入口，版本/路径/参数错会直接让链路不可用。

## 21.2 验证版事实（`dynamic_frame/ui/mgpu_ui.cpp`，7,631 行）

| 区块（近似行） | 内容 |
|---|---|
| 63–254 | 中英翻译表（所有静态文案查表） |
| 255–338 | 枚举 GPU 适配器 |
| 339–617 | `State`/`Profile`/`WinEntry`/`Hotkey`/`GameEntry`/`Ready`；内嵌日志/就绪检查 |
| 618–1014 | 控件 id / 选项表（每个 ini 键一行，带默认值/范围） |
| 1218–1274 | `fakerFG.ini` 读写（模板：精简/全量） |
| 1275–1977 | **一键部署 / 一键还原**：备份 `dxgi.dll`/`nvngx_dlssg.dll`，写别名，放 Intel 运行时 |
| 1978–2393 | profile 列表/重命名/漂移检测（ini 与 profile 不一致提示重新应用） |
| 2229–2798 | 每游戏一个配置文件（`profiles\*.ini`） |
| 2394–3273 | 本机游戏扫描（Steam/Epic/注册表/目录）+ PE 探测（2799） |
| 3346–3820 | 启动/停止 `dynamic_frame.exe`、解析 stdout 统计 |
| 3821–4255 | 布局/绘制（手绘控件、无子窗口，深色主题） |
| 4373–5952 | 日志面板/欢迎页/游戏库/候选 exe/高级抽屉/帮助 |
| 5953–6758 | 键盘/鼠标输入、热键 |
| 6759–7176 | 动作（安装/启动/保存/还原/诊断） |
| 6893–7176 | **UI Automation**（读屏支持） |
| 7595 | `wWinMain` |

关键事实：

- 全部控件自绘（无子窗口），布局/命中测试/焦点都是自己实现：**任何 UX 改动都碰绘制**。
- 资源/版本：`dynamic_frame_ui.rc` 提供图标/版本信息；`version.h` 是唯一版本号来源。
- 安装是**文件级可逆操作**：先备份原 `dxgi.dll`/`nvngx_dlssg.dll`，再写 `fakerFG.dll`
  别名；还原用备份。游戏运行中拒绝安装/还原。
- profile 与 ini 是两套数据：profile 保存 UI 选项，ini 是游戏侧实际配置；漂移会提示。
- 游戏扫描/PE 探测依赖注册表/目录，失败必须降级为“手动选 exe”，不能阻塞启动。
- 实时统计来自消费进程 stdout 的文本解析（`pair:`/OSD 行）；日志面板内嵌最后 400 行。
- 中英双语 + DPI 缩放 + 键盘操作 + UIA：这些都是产品要求，重写不能丢。

> 叠加窗口 / OSD / 输入穿透不属于外壳 UI（它跑在 consumer 进程里），见 `24_OVERLAY_INPUT.md`。

## 21.3 失败模式

| 编号 | 现象 | 原因 | 处置 |
|---|---|---|---|
| U1 | 安装后游戏起不来 | 别名覆盖错/未备份/架构不符 | 部署计划先校验 + 可逆备份 + 失败自动还原 |
| U2 | 配置不生效 | UI profile 与 ini 漂移 | 单一配置源/显式“应用”按钮/漂移检测 |
| U3 | 启动错进程/错参数 | 路径拼接/工作目录/引号 | 统一 `LaunchPlan`（exe/args/cwd/env） |
| U4 | 统计不刷新 | stdout 管道阻塞/解析失配 | 后台读线程 + schema 解析 + 超时 |
| U5 | 高 DPI 错位 | 未声明 DPI 感知 | `PER_MONITOR_AWARE_V2`（旧版已有） |
| U6 | 读屏不可用 | 自绘控件无 UIA | 保留 UIA provider（旧版 6893+） |
| U7 | 卸载残留 | 只删别名不还原备份 | 还原清单（manifest）+ 校验 |

## 21.4 重写方案（分层，先可测后画界面）

```text
include/mgpu/shell/
  profile.h         Profile{name, game_exe, options...} 纯数据 + 序列化
  ini_map.h         ini 键/默认值/范围/回显（单一来源）
  deploy_plan.h     安装/还原的**纯计划**：文件列表、备份、校验、回滚
  launch_plan.h     启动消费进程的 exe/args/cwd/env（纯数据）
src/shell/*_win.cpp 文件操作/注册表/进程/窗口（仅 Win32）
ui/                 绘制与交互（可后置）
```

规则：

1. **先计划后执行**：`deploy_plan`/`launch_plan` 是纯函数，可在 Linux 单测；
   Win32 层只执行计划，任何一步失败按计划回滚。
2. 配置文件只有一个 schema（`ini_map`）；UI 选项、ini 键、日志回显同源。
3. profile 只保存“用户选择”，不复制整份 ini；应用时由 `ini_map` 生成。
4. 进程管理：stdout 由后台线程读，UI 只消费解析后的事件；退出必须有超时与强杀选项。
5. 安装前检查：游戏是否运行、目标文件是否存在、磁盘可写、运行时文件齐全；
   任一失败给出可操作原因。
6. 诊断包：日志 + ini + profile + 设备/显示器 + metrics，一键打包；不包含用户隐私路径
   以外的内容（脱敏）。

## 21.5 验收

- 离线：`deploy_plan` 对“无备份/只读目录/缺运行时/游戏运行中”返回明确错误；
  回滚后文件 hash 与安装前一致；`ini_map` 生成/解析往返一致；`launch_plan` 引号/空格正确。
- Windows：安装→启动→还原全流程可逆；DPI/双语/UIA 不回归；统计 1 s 内刷新。
- 真机：换 profile 不需要手工改 ini；安装后游戏能开 DLSS-G 且 `pair:` 出现。

## 21.6 当前状态

- `mgpu_xessmfg` **尚无 UI 目标**；组件层（consumer/producer/fakerFG）可先用脚本驱动。
- 下一步（M9）：先落 `deploy_plan`/`ini_map`/`launch_plan` 三个纯逻辑 + 单测，
  再接 Win32 文件/进程层；绘制层最后迁移，避免 UX 与数据面同时改。

> **P6 已落地（2026-12-04）**：`ini_map` / `deploy_plan` / `launch_plan` 三个纯逻辑 + 单测；
> `tools/shell/mgpu_cli.cpp` 提供 `ini|deploy|launch|quirks` 只规划/回显（`mgpu_cli_smoke`）。
> Win32 文件/进程执行层与绘制层仍后置（真机 S5）。
