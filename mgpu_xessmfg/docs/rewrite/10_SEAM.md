# 10 注入 / 代理层（Seam）

## 10.1 职责与边界

在游戏进程里“变成一个看起来正常的 DXGI / DLSS-G / Streamline”，让游戏把该给的
资源与调用交出来；**不做**数据面（记录/传输/呈现都在 11+）。

边界：

- 只能改变“我们自己的回答与代理对象”，不能改写标题的资源状态；
- 不能在 DllMain 做 GPU/加载/钩子（`faker_fg.cpp:8-12` 的 CAPTURE_RULES）；
- 任何失败都必须降级到“游戏原生路径”，不得黑屏/崩溃。

## 10.2 验证版事实

| 机制 | 位置 | 要点 |
|---|---|---|
| 多别名部署 | `README`、`deploy_game.bat` | `dxgi.dll` / `nvngx_dlssg.dll` / 自有名；原文件先备份，可一键还原 |
| DXGI 代理 | `faker_fg/proxy_dxgi.cpp`（600/644 行） | 工厂 vtable 钩子 + ~20 个导出转发；`CreateSwapChainForHwnd` 被接管 |
| 模块加载拦截 | `faker_fg/proxy_kernel.cpp`（552 行） | LoadLibrary/GetModuleHandle/LdrLoadDll + GetProcAddress（kernel32+kernelbase）；**只路由** `NVSDK_NGX_Feature_FrameGeneration` |
| DLSS-G 回答 | `faker_fg/proxy_nvngx.cpp`（1198/1202）、`provider.cpp` | 自建 handle、CreateFeature/Evaluate/Release；其余特征转发真核 |
| 双实例桥 | `faker_fg.cpp` + `fg_internal.h::NgxBridge` | dxgi 实例为主，nvngx 实例转发，避免两份空管线 |
| Streamline 代理 | `faker_fg/proxy_streamline.cpp`（1696 行） | `sl.interposer` 代理；`slSetConstants` 捕获相机/矩阵；`slDLSSGSetOptions` 广播门控 |
| 架构伪装 | `proxy_kernel.cpp:216-341` | `slOnPluginLoad` 里临时改 `SystemCaps.adapters[].architecture` 再恢复 |
| XeFG 链钩子 | `faker_fg/fg_swapchain_hooks.cpp`（403/725） | XeFG 自建链的具体对象 vtable detour：Present/Present1/Resize/Fullscreen/waitable |

部署事实：UI 把 `fakerFG.dll` 写成 `dxgi.dll` / `nvngx_dlssg.dll`，Intel 运行时放
`<game>\fakerFG\`，游戏进程只从这里加载（README“它怎么工作”）。

## 10.3 失败模式 / 已知缺陷

| 编号 | 现象 | 原因 | 处置 |
|---|---|---|---|
| S1 | 不知道哪个实例在回答 | 多别名 + 桥 | 文档化 + 单一日志前缀；块 11 记录 `api_mode` |
| S2 | 非 RTX 无 FG 菜单 | 架构伪装依赖插件 JSON 结构 | 集中组件 + 布局断言 + 失败降级 |
| S3 | 游戏加载了别处的 `nvngx_dlssg` | Streamline 从驱动 `_nvngx.dll` 取入口 | GetProcAddress 层拦截（不是 exe 旁文件） |
| S4 | 全屏独占时 swapchain 不接管 | `CreateSwapChainForHwnd` 之外路径 | 记录并提示“无边框/窗口化全屏” |
| S5 | 注入后崩溃 | 在 DllMain 里 LoadLibrary/钩子 | 只在首个 CreateDevice/Present 后初始化 |

## 10.4 重写方案（mgpu_xessmfg）

目标结构（不复制旧源码，按契约重写）：

```text
include/mgpu/shim/
  proxy_swapchain.h      代理链接口（Present/Resize/Fullscreen/waitable）
  dlssg_sink.h           DLSS-G 回答接口（Create/Evaluate/Release + 记录回调）
  ngx_parameter.h        参数块只读视图（按名字取 resource/u32/f32/matrix）
  marker_stamper.h       颜色帧四角 marker 盖章
  producer_sink.h        记录 → 传输的粘合
  sl_constants_sink.h    相机/矩阵捕获
src/shim/*_win.cpp       仅 Windows 实现（vtable/MinHook/D3D）
```

规则：

1. 所有钩子先判断 `This` 是否我们的对象，不是则**原样转发**（永不改游戏对象语义）。
2. `provider` 只在**真实参数块**上改 FG 字段；不伪造资源。
3. 初始化顺序：设备创建后 → 读配置 → 装钩子 → 首次 Present 才建 GPU 对象。
4. 任何结果码（XeFG/NGX/SL）集中映射为可读名 + 一次性日志。
5. `MGPU_SHIM_LOG=1` 时输出“哪个 API、哪个实例、哪个 lane”三元组，便于真机定位。
6. **present 队列来源**：`IDXGIFactory::CreateSwapChainForHwnd/CreateSwapChain` 的 `pDevice`
   在 D3D12 下就是标题的 `ID3D12CommandQueue`；fakerFG 在这里把它交给 producer
   （`mgpu_capture_present_queue`），producer 才能 Signal frame fence、保证 MV/depth
   已提交完成。拿不到队列时不发布（宁可丢帧，不发坏数据）。

## 10.5 验收

- 离线：`tests/test_proto.cpp`（marker/present-id/frame-desc）+ 编译期接口检查。
- Windows：`mgpu_fakerfg` 编链通过；注入后日志出现
  `shim: dxgi=primary ngx=bridge lane=Upscaler` 且游戏能开 DLSS-G。
- 真机：Track A 对照——游戏画面正常、`provider: handle slot`/`CreateFeature is ours`
  只出现一次；关闭本工具后游戏恢复原生。

## 10.6 当前状态

- 接口头已在 `include/mgpu/shim/`；Windows 实现已在 `src/shim/`（MSVC 编链过）。
- **P1-6 已处理（2026-12-04）**：
  - `mgpu_win_shim`（含 `sl_capture`/`sl_proxy`/`dlssg_provider`/`proxy_swapchain`）
    **已整体链接进 `fakerFG.dll`**，不再逐个列源；
  - `src/producer/ngx_front_win.cpp` + `sl_arch_win.cpp` 有了自己的目标
    `mgpu_win_ngxfront`（依赖 `mgpu_minhook`）；`ngx_host_win.cpp` 只在
    `MGPU_LEGACY_MVRING=1` 时编译（它直接发布 MvDepthRing）；
  - `producer/faker_fg/` 旧仓副本已清理（P0-4）；ABI 头在 `third_party/mgpu_contract/`；
  - `MGPU_ProducerBootstrap` 仍无调用者（方案 A 不用它），已在注释标 legacy。
- 仍待：Windows 编链验证（本机 Linux 无法编译 Win 目标）+ 真机注入验证；
  `marker CSO` 改由 producer 自建 PSO（P2-2）。
