# 61. 原始 SL 数据集采集通路（消费端 dump）与离线复现前置

> 2026-12-21。对应代码：`src/runtime/host_dataset_dump_win.cpp`、`include/mgpu/runtime/dataset_dump.h`、
> `src/producer/sl_arch_win.cpp` / `src/shim/sl_proxy_win.cpp`、`include/mgpu/proto/sl_raw.h`、
> `include/mgpu/transport/xm_protocol.h`(v6)；脚本：`tools/perf/win/dump_pbz.bat`、
> `tools/perf/win/focus_pbz.ps1`、`tools/perf/win/check_dataset.py`。
> 说明：本文是最终口径；60 号文档 §5.12 中早期 `MGPU_CAPTURE_ONLY` / WGC dump 描述已过时，以本文为准。

## 1. 本轮进度总结（从“能跑 dump”到“PBZ 有效连续原始数据”）

| # | 现象 | 根因 | 修复 |
|---|---|---|---|
| 1 | PBZ 消费端 `flushing 0 frames` | 旧 `cdump_frame` 把纹理（colour sink / mv_local / depth_local）当 buffer 用 `CopyBufferRegion` → 静默失败；且在 prep list 提交前就自己 Execute | 重写 `host_dataset_dump_win.cpp`：在 prep list 上录 `CopyTextureRegion`（texture→arena/readback placed footprint），`cdump_commit` 后由 drain 线程按 prep fence 异步处理；mv/depth 在 flush 统一写盘；修正 mv/depth 头为 `{w,h,fmt,pitch}` |
| 2 | 90 帧但 seq 跳号 ~20% | WGC 路径按 marker/时间戳配对 + drain 只留最新，偶发跳过 publication | dump 改走 **stream 颜色协议**（颜色/MV/Depth 同 publication 同 seq）+ **`MGPU_STREAM_FIFO=1`**（`StreamColourSource::acquire` 走 `acquire_fifo`），`pair2 strict = 100%`，seq 连续 |
| 3 | 白屏/无显示 | 误用全局 `MGPU_CAPTURE_ONLY=1`（host 采集卡模式，无 pace/present；`PF_THREAD=1` 下主线程卡 `stage=pacing`、worker 空转 skip）；以及 stream packet 模式与 `PF_THREAD=1` 启动死锁 | 仅用新增 `MGPU_STREAM_FIFO=1` 做 FIFO；dump 流程固定 `MGPU_PF_THREAD=0`（单线程 capture+prepare+present） |
| 4 | 采集时游戏不在 1X / 抓到 FG 输出 | 需求为 1X 原始真帧；游戏内 DLSS FG 必须保持 ON 才会产生 SL tag/MV | 消费端 `MGPU_OWN_REAL_ONLY=1`（不跑 XeFG Execute、单 present/真帧）+ `MGPU_HOST_FG_K=4`（仅让 worker 仍解码 MV/DP）；不再要求关游戏内 FG |
| 5 | PBZ 无 `ScalingOutputColor`（`nocolour` 每帧 +1） | UE5/PBZ 只 tag Depth(0)/MV(1)/HUDless(2)/Backbuffer(53)，不 tag ScalingOutputColor(4) | shim `MGPU_SL_HUDLESS_AS_COLOUR=1` 把 HUDless 当 colour 发布（配 stream 颜色即得原始干净场景颜色；Steam 启动经 `mgpu_shim.ini` 生效） |
| 6 | `mv.raw` 全 0（多轮假象：焦点/HUDless/快照都排除了） | 游戏目录 `fr_codec.cfg` 内容为 **`d`**（只允许 depth 用 FR）→ 生产端 `fr_enabled(MV)=false`，每帧 `mv codec FAILED (input frame dropped)`，MV 槽未编码；depth 正常 | `fr_codec.cfg` → `1`；`mgpu_shim.ini` 追加 `MGPU_FR_CODEC=1`（Steam 启动稳定双流 FR）；生产端日志变为 `[fr] coded mv 4.1 MB/frame` / `[fr] coded depth 10.2 MB/frame` |
| 7 | 焦点切换时 `SetOptions mode=0`（UE 失焦临时关 DLSS-G） | UE DLSS-G 在窗口非前台时 `slDLSSGSetOptions(mode=0)`，MV/输入可能不更新 | `focus_pbz.ps1`（dump_pbz 启动 consumer 时后台自动把 PBZ 拉回前台 22s）；日志 `logs/focus_pbz.log` 记录实际前台 |
| 8 | MV tag 为 `eOnlyValidNow` 资源，且 `state=COPY_SOURCE` | 为避免后续复用/清零，在 tag 的 cmd list 上立刻快照到自有 4 槽环纹理（`MGPU_SL_MV_SNAPSHOT`，默认开），producer 输入按 COMMON 处理 | `sl_proxy_win.cpp` `g_mv_snap`（CropCopy 同尺寸 copy）；保留 `mvprobe`/`tag#` 诊断（`MGPU_SL_MV_PROBE`，默认开，仅最初几帧/16 tags） |

**最终有效数据集**：`E:\mgpu_dataset\pbz_slraw_20261221_052643`
- 450 文件 = 90 帧 × {colour,mv,depth}.raw + frame.bin + meta.txt；seq **297..386 连续**；
- 头：colour `(3840,2160,24,15360)`、mv `(3840,2160,34,15360)`、depth `(3840,2160,41,15360)`、frame.bin 1520B；
- MV 非零 98–100%，max|x|≈85–123px、max|y|≈74–89px（像素位移单位，mv_scale=1.0）；depth 0..0.029 reversed-Z；colour 为 HUDless 干净场景；
- `pair2 strict 100%`、`flush done (colour ok=270 fail=0 written_total=270)`；
- `sl_raw`: `valid=3 engine=1 tagmask=0x7`，`mvec=0.000260/0.000463`（=1/w,1/h，×宽高=1.0），`inv=1 camMotion=1 dilated=0 jittered=0`；
- 校验：`check_dataset.py <dir> --frames 90` → `RESULT: PASS (90 frames, 0 warns)`。

## 2. Dump 通路是否可独立（结论：消费端已可独立，脚本/前置需按游戏配置）

### 2.1 模块边界（已解耦）
- **消费端采集/落盘**：`src/runtime/host_dataset_dump_win.cpp`，只依赖 `dataset_dump.h` 接口（`cdump_enabled/frame/commit/begin_flush/note_*`）与 `XmFrameShared`。
  - 只由环境变量开启：`MGPU_DUMP_DATASET=<dir>`，不改变正常呈现路径（关闭时零开销）。
  - 支持两种颜色源：WGC 与 stream（统一在 `host_pipeline` 解码 MV/Depth 后调用；每次 prep 批最多一帧）。
  - 帧源：`fNNNNNN_*` 文件名中的 N = `XmFrameShared.frame_key`（stream packet 模式下=publication seq）；meta 的 `keys mv=.. dp=.. pres=..` 与 seq 对应。
- **原始 SL 元数据**：`include/mgpu/proto/sl_raw.h`（`SlRawSnapshot`），shim 写跨 DLL 块 `Local\mgpu_slraw_v1`，producer 拷进 `XmFrameShared.sl_raw`（协议 **v6**，1520B）。
- **原始 SL 像素**：当前数据集的 mv/depth/colour 即 SL lane 原始值：
  - MV：shim `g_mv_snap` 快照原值（R16G16_FLOAT，像素位移单位）；
  - Depth：shim wide→R32_FLOAT 逐值转换 + 同网格裁剪（PBZ 4K 无裁剪/无重采样）；
  - Colour：`MGPU_SL_HUDLESS_AS_COLOUR=1` 时的 SL HUDless 原图（R10）。
- **游戏相关外壳**：`dump_pbz.bat`（PBZ 路径/ini/前台 helper/1X 开关）与 `cons_pbz.bat`；不是 dump 本体。

### 2.2 数据集格式（与复现台/2077 一致）
- `fNNNNNN_colour.raw`：16B 头 `{u32 w,h,fmt,row_pitch}` + 像素（R10G10B10A2）
- `fNNNNNN_mv.raw`：`{w,h,34,pitch}` + R16G16_FLOAT（像素空间位移；XeFG mv_scale 用 1.0）
- `fNNNNNN_depth.raw`：`{w,h,41,pitch}` + R32_FLOAT（reversed-Z，`inv=1`）
- `fNNNNNN_frame.bin`：`XmFrameShared`（v6，含相机/jitter/mv_scale/flags/`sl_raw`）
- `fNNNNNN_meta.txt`：文本摘要（含 `sl_raw*`）

### 2.3 关键环境变量（消费端，通用）
| 变量 | 用途/推荐值 |
|---|---|
| `MGPU_DUMP_DATASET=<dir>` | 开启采集并指定目录（唯一必填） |
| `MGPU_DUMP_FRAMES` | 帧数（4K 30Hz 下 90 ≈ 3s；默认 90） |
| `MGPU_DUMP_ARENA_MB` | colour 显存 arena（4K R10 ≈33.2MB/帧；5GB 余量→3072；不要超过余量） |
| `MGPU_DUMP_DELAY_MS` | 开始采集前延迟（默认 10000，先进入运动状态） |
| `MGPU_DUMP_SAMPLE=1` | drain 打印首帧 mv/dp 读回样本（调试） |
| `MGPU_OWN_REAL_ONLY=1` | 1X 真帧（不 Execute/不插值；采集必须） |
| `MGPU_HOST_FG_K=4` | 固定 k（仅让 worker 走 MV/Depth 解码通路） |
| `MGPU_PF_THREAD=0` | stream packet 模式必须单线程（避免启动死锁） |
| `MGPU_COLOUR_PROTO=stream` | 颜色走同 publication（连续帧前提） |
| `MGPU_STREAM_FIFO=1` | stream 取帧 FIFO（不跳帧；不要用 MGPU_CAPTURE_ONLY） |
| `MGPU_MV_SCALE_PCT=100`、`MGPU_FR_CODEC=1`、`MGPU_MV_IMPL=fr_direct`、`MGPU_DP_IMPL=fr_direct` | 与 cons_pbz 默认一致（4K 100% 无损 fr_direct） |
| `MGPU_HOST_SECS` | consumer 运行时长（含延迟+采集+layout 重启余量；默认 28） |

### 2.4 游戏/车道前置（按游戏检查）
1. **SL tag lane（当前 PBZ）**：`MGPU_SL_TAG_LANE=1`、`MGPU_FAKE_SL_PLAYER=1`、`MGPU_STRIP_DLSSG=1`、`MGPU_CAM_MODE=-1`；
   游戏内 DLSS SR ON + DLSS FG ON；无 ScalingOutputColor 的 UE5 标题设 `MGPU_SL_HUDLESS_AS_COLOUR=1`（Steam 启动写 `mgpu_shim.ini`）。
2. **颜色连续**：stream 颜色 + FIFO；WGC 仅临时视觉对照（会跳帧）。
3. **1X**：`MGPU_OWN_REAL_ONLY=1` + `MGPU_HOST_FG_K=4`（别在游戏里关 FG）。
4. **FR 开关一致性**：游戏目录 `fr_codec.cfg` 必须允许 MV+Depth（`1`）；`mgpu_shim.ini` 加 `MGPU_FR_CODEC=1`。
   核对 `xess_mfg_producer.log`：必须有 `[fr] coded mv …`，不能有 `mv codec FAILED`。
5. **前台焦点（UE）**：`focus_pbz.ps1` 保持游戏前台；`fakerFG.log` 采集期间 `SetOptions mode=1`；
   `logs/focus_pbz.log` 应显示 `fg=PBZ`。
6. **NGX / upscaler lane**：设 `MGPU_FG_LANE=ngx|upscaler`（需游戏对应 lane 有记录；`sl_raw` 可能 valid=0，其余文件格式相同）。
7. **新游戏接入步骤**：复用 `cons_xxx.bat`（至少 dump/1X/stream/FIFO/PF_THREAD=0 变量）+ 一个前台 helper（如需）+ `MGPU_FR_CODEC=1`/`fr_codec.cfg=1` + `MGPU_SL_HUDLESS_AS_COLOUR=1`（若只有 HUDless）。

## 3. 数据校验（新工具）
`tools/perf/win/check_dataset.py`（同步在 `E:\mgpu_trackb_test\check_dataset.py`）：
```bat
python check_dataset.py <dataset_dir> --frames 90
```
检查：帧号连续/缺失、三类 raw 的 16B 头与文件大小、meta keys 与 seq 一致、colour/depth 非空且变化、
**MV 必须非零且有限**（全 0 直接 FAIL）、打印 mv 非零占比/max、depth 范围、sl_raw 摘要。
最终数据集结果：`RESULT: PASS (90 frames, 0 warns)`。

## 4. 离线复现前置（新对话直接用）
- 数据集：`E:\mgpu_dataset\pbz_slraw_20261221_052643`（保留；之前 044649/045623/051355/051816 等 MV=0 数据集删掉）。
- 复现台二进制：`E:\mgpu_trackb_test\bin`（consumer `mgpu_vrr_host.exe` 含 dump/stream-FIFO 修复）；
  PBZ 目录当前部署：`fakerFG.dll/dxgi.dll/nvngx_dlssg.dll=dddf48ef…`、`xess_mfg_producer.dll=88b851bd…`；
  `fr_codec.cfg=1`、`mgpu_shim.ini` 含 `MGPU_SL_HUDLESS_AS_COLOUR=1`、`MGPU_FR_CODEC=1`。
- 复现台重放（harness 以 `--data <dir>` 加载 colour/mv/depth/frame.bin，按 `MGPU_HARNESS_DATASET_COLOUR=1` 循环注入）；
- 首批 A/B 矩阵：
  1) `MGPU_HARNESS_RAW_SL=0`（用 meta 派生相机）vs `1`（raw sl::Constants 全字段）vs `2`（叠加 raw `cameraViewToClip/clipToPrevClip`）；
  2) `MGPU_MV_SIGN_X/Y=±1`、`MGPU_JITTER_SIGN_X/Y=±1`、`MGPU_JITTER_SCALE=0/1`、`MGPU_XEFG_TRANSPOSE=1`；
  3) `MGPU_OWN_DEPTH_INV=1`（reversed-Z）、`MGPU_OWN_JITTERED_MV`（PBZ 曾 -3，单独验证）、`MGPU_OWN_NDC_MV=0`；
  4) 可选 `MGPU_OWN_UI_MODE`（当前 colour 是 HUDless 无 UI；PBZ 还 tag 了 `type=53 Backbuffer`（带 UI），后续可用于“带 UI 显示/合成”）。
- 观察指标：边缘/模型伪影是否随上述项变化；输出 `[own] exec`、`[diag3]`；记录每项 dataset/命令/结果（**已完成，见 62 号文档**）。

## 5. 剩余事项
- UI 显示：PBZ `Backbuffer(53)` tag 可用于带 UI 的画面显示/合成（目前 dump 颜色=HUDless，采集时画面无 HUD）。
- 新游戏通用脚本：把 `dump_pbz.bat` 的参数化外壳抽成 `dump_generic.bat`（目前按文档清单复制即可）。
- ✅ `MGPU_SL_MV_PROBE`/`tag#` 诊断日志已改为**默认关**（`MGPU_SL_MV_PROBE=1` 才打开；`mvprobe` 与 `tag#` 同属该开关；功能性 `MGPU_SL_MV_SNAPSHOT` 仍默认开）。
- SL1 / NGX lane 的 `sl_raw` 全字段扩展（当前主要在 SL2 tag lane 验证）。
