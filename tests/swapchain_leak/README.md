# swapchain_leak — 每次 flip 的 13 KB 是 AMD 自己漏的

一个**只有 DXGI + D3D12** 的 Present 循环：没有 `libxess_fg.dll`、没有 `libxell.dll`、
没有 XeFG 的 proxy swapchain、没有 WGC、没有跨卡拷贝。它只做

```
Reset → ClearRenderTargetView → ExecuteCommandLists → Present(0, 0)
```

然后每 250 ms 记一次 `WorkingSetSize` / `PagefileUsage` / 句柄数。

## 为什么需要它（2026-11-28）

`dynamic_frame` 的 host 内存泄漏被定量成
**12.7 KB × 每秒交给 swapchain 的图像数**（`DESIGN_RENDER_SIDE_2026-11-28.md`
§7.13–§7.19）：k=4/30 fps 与 k=2/60 fps 都是 1.5 MB/s，`--no-fg`（60 图/s）是 0.77 MB/s。
这个边界的**两侧**分别是 `libxess_fg` 的 proxy swapchain 和 AMD UMD 的 flip，
而 `--no-fg` 只是让 XeFG *不插值*——DLL 仍然加载、`InitFromSwapChainDesc` 仍然执行、
每一次 Present 仍然走 `xefgSwapChainPresent`。所以真机配置分不开两侧。

这个程序把 Intel 从进程里整个拿走，只留下 AMD 的 flip 路径。

## 构建与运行

```bash
# WSL（从仓库根目录）：产物在 build/swapchain_leak.exe
./scripts/build_m0.sh swapchain_leak

# Windows 开发者命令行（在本目录）
build.bat <repo> swapchain_leak.cpp
```

```bat
rem 4K、120 flips/s、60 秒 —— 与消费者的参数一致
swapchain_leak.exe --sec 60

rem 对照：60 flips/s（预期泄漏率正好一半）
swapchain_leak.exe --sec 60 --rate 60

rem 其它开关
swapchain_leak.exe --sec 30 --w 1280 --h 720   :: 小分辨率
swapchain_leak.exe --sec 60 --sdr             :: 不设 HDR10 色彩空间
swapchain_leak.exe --sec 60 --tearing         :: ALLOW_TEARING + Present flag
swapchain_leak.exe --sec 60 --adapter 0        :: 指定适配器（默认=窗口所在显示器的适配器）
```

窗口是无边框、置顶、铺满主显示器；画面是缓慢变化的暗色，用来确认 flip 在流动。
按 Ctrl+C 或关窗口可提前结束（`--csv` 里已经写下的采样不会丢）。

## 实测（2026-11-28 05:38–05:47，本机）

同一份 exe、同样 4K、同样 `--sec`，只改一个参数：

| 运行 | 适配器 / UMD | flips/s | MB/s | **KB/flip** | 句柄 |
|---|---|---|---|---|---|
| `--sec 60` | AMD 6750 GRE / 32.0.21045.29003 | 120.0 | +1.565 | **13.4** | 325→327 平 |
| `--sec 60 --rate 60` | 同上 | 60.0 | +0.768 | **13.2** | 平 |
| `--sec 30 --sdr` | 同上 | 119.7 | +1.53 | 13.0 | 平 |
| `--sec 30 --w 1280 --h 720` | 同上 | 117.8 | +1.59 | 13.8 | 平（5 s 冒烟） |
| `--sec 30 --adapter 1` | **NVIDIA 3080 Ti / 32.0.16.1742** | 119.8 | **−0.024** | **−0.2** | 平 |

消费者（`dynamic_frame`）在同一台机器上是 12.7–13.2 KB/图 × 120 图/s = 1.5 MB/s，
把它自己的 4 组（k=2 / k=4 / `--no-fg` / PDH 20×）全部覆盖。

⇒ **泄漏是 AMD UMD 每次 flip 的分配**：同一个 `dxgi.dll`、同一份代码，换到 NVIDIA 的
输出上就是 0；与 libxess_fg / libxell / WGC / 跨卡拷贝 / 我们的每帧代码都无关，
与分辨率无关，与 HDR10 无关。

## 输出怎么读

```text
[leak] ws      92.8 ->  187.9 MB   lsq +1.580 MB/s   (+95.1 MB)
[leak] per flip: 13.2 KB ws
```

- `per flip` ≥ ~6 KB → **进程里没有任何 Intel 代码时依然漏** ⇒ 每张图的分配在
  AMD UMD / DXGI 的 flip 路径上。降级驱动有意义；这个程序就是给 AMD 的最小复现。
- `per flip` ≤ ~2 KB → 平 ⇒ 分配需要 `libxess_fg` / `libxell`（Intel）。
  AMD 侧任何动作都不会有用。
- 中间值 → 按 flip 率换算后与消费者的 12.7 KB/图 对照，并把 `--csv` 发回来。

`--csv` 默认写 `swapchain_leak.csv`（`t_s,ws_mb,commit_mb,handles,flips`，250 ms 一行），
离线复算斜率比读屏更准。
