# OptiScaler 在 “DLSSG 输入 → XeFG 输出” 链路上怎么处理 MV / Depth
（源码走读，2026-12-12；回答“它用低分辨率数据，还是对高分辨率数据做了特殊处理”）

> 证据全部来自本机完整源码 `third_party/OptiScaler-master/`（上游 master 快照）。
> 我们的实现用 `mgpu_xessmfg/`、`lock_frame/` 的 `file:line` 对照。
> **本文只有结论，没有改代码。**

---

## 0. 一句话结论

**两个都不是。**

- OptiScaler **不重采样、不降采样、不做 MV dilation**。它把游戏自己 tag 的那张
  `MotionVectors` / `Depth` **原样**交给 XeFG，`resourceSize` 用**纹理自己的尺寸**
  （`Streamline_Inputs.cpp:409-417`、`XeFG_Dx12.cpp:218-225`）；
- 对“高分辨率（dilated / display-res）MV”它**不转换**，而是**一次闸门**：
  `IsLowResMV() || nativeAA || ForceFGRenderSizeMVs quirk || IgnoreInitChecks`
  不成立就**直接把 FG 关掉**（`XeFG_Dx12.cpp:593-595`、`menu_common.cpp:5763-5786`）。
  宁可不开，也不喂错分辨率的 MV，更不会为它造一张低分辨率副本；
- 唯一两处“加工”都不是改分辨率：`camera_motion`（只在游戏**没写** MV 时用深度+重投影
  补一张速度图，输出尺寸 = **被 tag 的那张 MV 的尺寸**，`XeFG_Inputs_Dx12.cpp:267-274`）
  和 `depth_scale`（只做 `depth / DepthScale` 的值域归一，`DS_Common.h:24-35`）。

⇒ 它把“高分辨率 MV 很贵”这个问题**用“不提供”解决**：`HIGH_RES_MV` 只是把游戏的声明
透传给库（`Streamline_Inputs.cpp:106-125` → `XeFG_Dx12.cpp:366-367`），性能代价仍由库承担。

---

## 1. 它读到/传出的 MV 分辨率 = 游戏那张纹理的 extent（不参与任何缩放）

DLSSG（Streamline）车道，`inputs/FG/Streamline_Inputs.cpp`：

```cpp
409: uint64_t width  = tag.extent ? tag.extent.width  : (isVulkan ? tag.resource->width : desc.Width);
410: uint32_t height = tag.extent ? tag.extent.height : (isVulkan ? tag.resource->height : desc.Height);
412: if (type == FG_ResourceType::Velocity) { mvsWidth = width; mvsHeight = height; }   // 只记录
...
453: Dx12Resource res{};
456: res.cmdList = (ID3D12GraphicsCommandList*) cmdBuffer;
457: res.width  = width;
458: res.height = height;
463: state.currentFG->SetResource(&res);          // 原纹理，原尺寸
```

传出时也不改：`framegen/xefg/XeFG_Dx12.cpp`

```cpp
222: resourceParam.resourceBase = { fResource->left, fResource->top };
223: resourceParam.resourceSize = { (uint32_t) fResource->width, fResource->height };
224: resourceParam.pResource   = fResource->GetResource();      // 就是游戏那张
...
1622: result = XeFGProxy::D3D12TagFrameResource()(_swapChainContext, tagCmdList, frameId, &resourceParam);
```

全仓库**没有任何 MV/depth 的缩放 shader**：`OptiScaler/shaders/` 下只有
`camera_motion/`（补速度）与 `depth_scale/`（值域），没有 resample / dilate / half-res pass。

---

## 2. “高分辨率（dilated）MV” 只有两条处理路径：记 flag、关 FG

**(a) 记 flag**（只影响库内部行为，不改数据）：`inputs/FG/Streamline_Inputs.cpp:106-125`

```cpp
if (data.motionVectorsDilated)
    config->FGXeFGHighResMV = (data.motionVectorsDilated == sl::Boolean::eTrue);   // 写回 ini
    config->SaveXeFG();
```

→ `framegen/xefg/XeFG_Dx12.cpp:366-367` / `:382-383`
`params.initFlags |= XEFG_SWAPCHAIN_INIT_FLAG_HIGH_RES_MV;`（并 `_constants.flags |= DisplayResolutionMVs`）。
这个 flag 的语义就是“**MV 是交换链分辨率**”（`xefg_swapchain.h:91`、
`xess_fg_developer_guide_english.md:360`）。

**(b) 关 FG**（真正的“处理”）：`framegen/xefg/XeFG_Dx12.cpp:588-596`

```cpp
bool nativeAA = false;
if (activeFgInput == FGInput::Upscaler && currentFeature != nullptr)
    nativeAA = currentFeature->RenderWidth() == currentFeature->DisplayWidth();

if (swapchain && fgContext && !_isActive &&
    (IsLowResMV() || nativeAA ||
     (gameQuirks & GameQuirk::ForceFGRenderSizeMVs) ||
     Config::Instance()->FGXeFGIgnoreInitChecks.value_or_default()))
{ SetEnabled(true) ... }
```

`IsLowResMV()` 就是 `!DisplayResolutionMVs`（`framegen/IFGFeature.cpp:167`）。
菜单侧同一判据 + 明确提示：`menu/menu_common.cpp:5763-5766 / 5783-5785`

```cpp
const bool correctMVs = fgOutput->IsLowResMV() || nativeAA ||
                        (gameQuirks & GameQuirk::ForceFGRenderSizeMVs) || ignoreChecks;
if (!correctMVs) { config->FGEnabled.set_volatile_value(false); ... }
ImGui::TextColored(StatusError(), "Requires disabling dilated motion vectors");
```

例外只有三种，**都不含“把高分辨率 MV 转成低分辨率”**：

| 例外 | 位置 | 实际做的事 |
|---|---|---|
| `nativeAA`（渲染==输出） | 同上 | 高分辨率 == 渲染分辨率，语义上就合法 |
| `ForceFGRenderSizeMVs` quirk | `misc/GameConfigs.cpp:205-209`（Where Winds Meet，“…required to avoid forced DLSS dilated MVs”） | **只跳过闸门**；MV 本来就是 render 尺寸 |
| `IgnoreInitChecks` | 菜单开关 | 同上，跳过检查；提示写明 “Don't use this option to skip MV size warning for UE games! … might cause crashes and bad IQ!” |

---

## 3. `motionVectorScale`：唯一“跟着实际那张纹理走”的量

这是整条链路里最值得抄的一条不变量。`inputs/FG/Streamline_Inputs.cpp:243-250`

```cpp
// Streamline is not 100% clear on if we should multiply by resolution or not.
// But UE games and Dead Rising expect that multiplication to be done, even if the scale is 1.0.
bool multiplyByResolution = true;
if (multiplyByResolution)
    fgOutput->SetMVScale(data.mvecScale.x * mvsWidth, data.mvecScale.y * mvsHeight);
```

`mvsWidth/mvsHeight` = **本帧真正被 tag 的那张 MV 纹理的尺寸**（§1 的 412-417）。
所以 scale 的量纲恒为“**这张 MV 纹理的像素**”，与它到底是 render 尺寸、display 尺寸、
还是 33% 尺寸**无关** —— 换纹理尺寸时 scale 自动跟着走。

游戏自己 tag 的 XeFG 车道同理，只有 NDC 才换算（`inputs/FG/XeFG_Inputs_Dx12.cpp:511-530`）：

```cpp
float mvScaleX = data->motionVectorScaleX;                 // 游戏自己报的
float mvScaleY = data->motionVectorScaleY;
if (CameraMotionFill()) { mvScaleX = mvScaleY = 1.0f; }     // 相机运动 shader 输出的是像素
else if (_initParams.initFlags & XEFG_SWAPCHAIN_INIT_FLAG_USE_NDC_VELOCITY) {
    mvScaleX *= _mvSize.x *  0.5f;                          // _mvSize = tag 的 MV 尺寸
    mvScaleY *= _mvSize.y * -0.5f;
}
fg->SetMVScale(mvScaleX, mvScaleY, index);
```

`_mvSize` 在 tag 时更新（`:560-561`：`if (type == XEFG_SWAPCHAIN_RES_MOTION_VECTOR) _mvSize = data->resourceSize;`）
—— 又一次是“**以实际 tag 的 extent 为准**”。

---

## 4. Depth：与 MV 完全同路，两处加工都不是改分辨率

- **tag**：`XeFG_Inputs_Dx12.cpp:563-572` 把 depth 与 MV 同等对待（“game tags depth and motion vectors again”），
  尺寸来自各自 `resourceSize`（`:574-583`）；库侧只看“有没有”，不看“多大”
  （`XeFG_Dx12.cpp:697-704`：`Depth`/`Velocity` 任一没 ready 就 skip 本帧）。
- **深度分辨率 ≠ MV 分辨率时**，只有 `camera_motion` 那条路会吃到：它用
  `DepthScaleX/Y = depth.width / velocity.width` 采样（`XeFG_Inputs_Dx12.cpp:271-274` →
  `shaders/camera_motion/CM_Common.h:62-63`）。也就是说“不同尺寸”在它这里只是**采样比例**问题，
  依旧不做重采样。
- **`depth_scale` 是值域不是分辨率**：`shaders/depth_scale/DS_Common.h:30-34`
  `DestinationTexture[pixel] = saturate(srcColor / DepthScale);`，输出缓冲建成与源同尺寸
  （`DS_Dx12.cpp:10-32`），只在 `FGEnableDepthScale` 打开时替换原 depth
  （`Upscaler_Inputs_Dx12.cpp:191-218`）。

---

## 5. Upscaler 车道（“复用 DLSS 的那次 dispatch”）—— 与我们最像的一条

`inputs/FG/XeFG_Inputs_Dx12.cpp:745-810`（`SetUpscalerInputs`），触发条件是
“游戏自己 tag 了 XeFG 的其它输入，但**没有** tag depth/MV”（CP2077 的 DLSS 就是这种）：

```cpp
757: // Cyberpunk 2077 only skips them with DLSS, the game's own tags are used whenever they come
758: if (_gameDepthMV[index]) return;
764: _constants.flags.set(FG_Flags::JitteredMVs, feature->JitteredMV());
765: _constants.flags.set(FG_Flags::DisplayResolutionMVs, !feature->LowResMV());   // 以游戏声明为准
769: parameters->Get(NVSDK_NGX_Parameter_MV_Scale_X, &mvScaleX);                  // 游戏报的 scale
771: fg->SetMVScale(mvScaleX, mvScaleY, index);
787: res.width  = feature->LowResMV() ? feature->RenderWidth() : feature->TargetWidth();   // 只声明 extent
788: res.height = feature->LowResMV() ? feature->RenderHeight() : feature->TargetHeight();
793: fg->SetResource(&res);                                                        // 纹理原样
802: res.width  = feature->RenderWidth();    // depth 按 render 尺寸声明
803: res.height = feature->RenderHeight();
```

要点三条：

1. **没有拷贝、没有缩放**，只是把 NGX 参数里的两个 `ID3D12Resource*` 直接交给 FG；
2. **extent 按游戏声明写**（`LowResMV` 决定），如果游戏撒谎（说 low-res、纹理其实是
   display-res），tag 出去的只是左上角一块 —— 这是“信任声明”的代价，它并不校验；
3. 相机运动填充那条路（`CameraMotionFill()`，`:590-605`）用 `FillVelocity()` 换掉原 MV，
   **输出尺寸仍等于被 tag 的 MV 尺寸**（`:267-274`）。

---

## 6. 官方指南怎么说 —— 这解释了它为什么敢于“不处理”

`third_party/xess/doc/xess_fg_developer_guide_english.md`：

```text
791-801  Valid regions must satisfy: motion vectors and depth have the same resourceSize
         HUD-less, UI, and back buffer have the same resourceSize
807-816  Motion vectors ... in pixels ... can be low-res (default and recommended) or high-res.
         Low-res MV = 2D texture at the resolution of the input to Super Sampling pass or TAAU;
         high-res MV = 2D texture at the target resolution.
818-820  > Using high-res motion vectors can greatly reduce performance of frame generation
         > especially at higher resolutions, so we generally recommend to use low-res motion vectors.
826-835  XeSS-FG also expects the high-res MV to be dilated ... Low-res MV are not dilated ...
         XeSS-FG internally upsamples motion vectors to the target grid and uses the depth
         texture to dilate them.
847-853  Any depth format ... Buffer size must be the same as the Motion Vectors buffer size.
```

⇒ ① “同尺寸”约束是 **MV == depth**，不是 **MV == backbuffer**（例子里直接用 MV 纹理的 `desc`）；
② 低分辨率是官方推荐，**上采样与 dilate 由库自己做**；
③ 高分辨率 MV 的损失发生在库内部，OptiScaler 没有任何手段替库规避 —— 所以它的策略是
“要么低分辨率，要么不开”。

---

## 7. 对我们的含义（`mgpu_xessmfg` 现状对照）

| 项 | OptiScaler | 我们（2026-12-12） | 判断 |
|---|---|---|---|
| MV/Depth 内容 | 原样透传，绝不缩放 | 生产端按 `MGPU_MV_SCALE_PCT` **联合重采样**到槽尺寸（`xm_producer_win.cpp:2340-2365` + `shaders/mv_depth_upscale.hlsl`） | 我们多做了一步，但这正是“降传输 + 降库开销”的来源，**保留** |
| 传给 XeFG 的 `resourceSize` | 纹理真实 extent | `tag_res()` 用 `desc.Width/Height`（`consumer_main_win.cpp:596-602`） | 一致 ✅ |
| `HIGH_RES_MV` 标志 | 跟随游戏声明（`!LowResMV`） | **从来不置**（`xess_fg_backend_win.cpp:312-313` 只有 `INVERTED_DEPTH`） | 对我们正确：tag 的是 ≤render 的网格，置上才是错的 |
| 自己做 MV dilate | **不存在** | 不存在 | 一致 ✅（不要加） |
| `up2` 放大回输出尺寸 | 不存在（不放大） | 默认关（§23.2），100% 时直通 local | 一致 ✅ |
| MV 与 Depth 同尺寸 | 指南硬约束，靠“游戏自己给的”保证 | 共用 `w_s/h_s`，joint pass | 一致 ✅ |
| **`motionVectorScale` 与 tag 网格的关系** | **恒为 `mvecScale × 已 tag 的 MV 宽度`** | 直接透传游戏的 `mv_scale`（`host_present_win.cpp:612-613` ← `ring.camera()`/`frame_meta`），**内容缩小后没有按比例改** | ⚠ **唯一需要确认的量**，见 7.1 |

### 7.1 唯一待确认项：缩小 MV 网格后 `mv_scale` 要不要同比缩小

XeFG 的 MV 约定是“**像素 / 按 MV 纹理自身分辨率**”（`OPTISCALER_NOTES.md` §1 的
`CM_Common.h` 一手证据 + 本文 §3 的 scale 公式）。那么把 MV 纹理从 render 尺寸缩到
`pct%` 之后，同样的数值场对应的“像素”也变小了 `pct%`，理论上 scale 要同比缩小。

我们目前**没有**做这件事（producer 只裁内容，`g_meta.mv_scale_*` 原样带过去，
`xm_producer_win.cpp:1886-1887`；host 直接喂给常量）。两种可能：

- **A. 库按 tag 的 `resourceSize` 自归一** ⇒ 现状正确，什么都不用改；
- **B. 库把 `mv_scale` 当绝对像素** ⇒ coarse（33%）下运动量被放大约 3×，症状是
  “沿运动方向的过度位移/撕裂”，而不是我们看到的“轻微边缘伪影”。

真机 coarse 只有“一定边缘伪影”（`43_FLOW_AUDIT.md` §23.6），所以更像 **A**；
但这条**必须实测确认**，因为它同时决定“coarse 还能不能再往下压”。

验证（只读现有日志 / 一个临时开关，不写新管线）：

1. 开 `MGPU_OWN_DIAG=1` 取 `[diag3] consts: mv_scale=(...)`，与 producer 的
   `slots: mv/depth content = 33% of render` 对照 —— 先确认现在喂进去的是 render 值还是已缩放值；
2. 同场景 A/B：`mv_scale` 原值 vs `mv_scale × pct/100`，慢速平移看**物体边缘是否沿运动方向拉开**；
   A 成立 ⇒ 两档无可测差别；B 成立 ⇒ 改过的那档明显更干净；
3. 两档的 `exec` / `rpp` 应当几乎不变（scale 只进常量，不改采样量）—— 用 `97_scenario.bat coarse` 跑。

### 7.2 明确“不要做”的三件事（OptiScaler 也没有）

1. **不要自己做 MV dilation**：低分辨率路径的 dilate 是库内部用 depth 做的（指南 832-835），
   在外面 dilate 只会把库要的东西提前糊掉；
2. **不要置 `HIGH_RES_MV`**：除非哪天真把 MV tag 到后缓冲尺寸；
3. **不要为“MV 分辨率 ≠ depth 分辨率”写重采样**：OptiScaler 的答案是从源头保证同尺寸
   （我们的 joint `w_s/h_s` 已经做到），`camera_motion` 的 `DepthScale` 采样只是补速度的副产品。

---

## 8. 复现（全部命令只读）

```bash
O=third_party/OptiScaler-master/OptiScaler

# 1) tag 时用纹理真实 extent、原样传出
grep -n "mvsWidth\|res.width" $O/inputs/FG/Streamline_Inputs.cpp | head
grep -n "resourceSize\|pResource" $O/framegen/xefg/XeFG_Dx12.cpp | head -20

# 2) dilated 的闸门
grep -rn "IsLowResMV()\|Requires disabling dilated" $O/framegen/xefg/XeFG_Dx12.cpp $O/menu/menu_common.cpp

# 3) mv scale 跟随 MV 纹理
grep -n "SetMVScale\|mvecScale" $O/inputs/FG/Streamline_Inputs.cpp

# 4) 没有任何 MV 缩放 shader
ls $O/shaders; ls $O/shaders/camera_motion $O/shaders/depth_scale

# 5) Upscaler 车道（NGX 参数直取）
sed -n '745,810p' $O/inputs/FG/XeFG_Inputs_Dx12.cpp

# 6) 官方指南原文
sed -n '791,853p' third_party/xess/doc/xess_fg_developer_guide_english.md
```

---

## 9. 旁证：`third_party/dlssg_for_sm86-main` 的文档（它自己实现了一整套 XeFG runner）

这个项目把 `Evaluate` 换成了自己的 CUDA 图（自己跑 model 15 / 18），所以它的文档相当于
“另一个 XeFG 实现”的取舍记录。相关条目全部指向同一个结论：**不转换，要么同尺寸，要么报错**。

| 位置 | 内容 | 对我们的含义 |
|---|---|---|
| `docs/ARCHITECTURE.md:563` | “**MV 与深度矩形不同**、输出与后缓冲不同是 `xefg_kernel_fatal`”（进程 `0xE0D55001` 退出） | 只要求 **MV==depth**，不要求 ==后缓冲 —— 与指南 §6 及我们 §23 实测一致 |
| `README.md:326` / `docs/INSTALL.md:130` | 运行期发现的“缺后缓冲/深度/MV/插帧输出、**尺寸不一致**、录制失败”都是错误级 `xefg_kernel_fatal`；XeSS 跑不了**不改跑 DLSS** | 没有“尺寸不对就缩一下”的兜底，与 OptiScaler 的“宁可不开”同构 |
| `docs/ARCHITECTURE.md:541`、`:573` | `MvecScale` 只是从参数块读出的输入；`xefg_context` 记录“每个输入的格式与矩形” | 它也只信“传进来的矩形”，不重采样 |
| `docs/ARCHITECTURE.md:543`（M3 历史） | “R1：**上一帧的深度 / MV / UI / mvScale 不影响输出**”，历史 = 上一帧网络源 + 抖动 + 矩形 | 说明 model 18 侧 MV 只在同帧内消费 |
| `docs/INSTALL.md:165` / `README.md:32` | `[XeSSFG] FlowResolution` = `Coarse`/`Middle`/`Fine`（内部 `0x410`/`0x408`/`0x208`）+ `CoarseAt4K`（输出 ≥ 3840×2160 自动 Coarse）；4K Coarse 比 Middle **每生成帧省 0.45–0.52 ms** | 它降开销用的是**库内部光流档位**，不是缩 MV 纹理 —— 与我们的 fine/middle/coarse 是“同族旋钮、不同作用点” |
| `README.md:21` | `MvecJittered=1` 是把 model 18 的抖动项 `(j_p − j_c)·(1 − t)` 移植进 D31（+0.08 ms@1440p / +0.17 ms@4K） | 对 MV **语义**的加工，不改分辨率 |
| `docs/CAPTURE_SR.md:234` | `MVLowRes` 只作为 **DLSS-SR** 的内核族选择位（内核名里的 `mvlo`/`mvhi`）出现 | 与 FG 输入分辨率无关，别混用 |

**关键差别**：它的 `FlowResolution` 是**自建 runner 的内部参数**。公开的
`third_party/xess/inc/xess_fg/xefg_swapchain.h` / `_d3d12.h` 里**没有**任何
flow / resolution / quality 旋钮（grep 过，只有补丁版本注释与堆尺寸注释）
⇒ 我们用真 `libxess_fg.dll` 时没有这条捷径，**能动的只有我们喂进去的 MV/depth 分辨率**，
也就是现有的 fine / middle / coarse 阶梯。这一点反过来支持 §7 的结论：
我们的档位表是唯一可控的旋钮，`mv_scale` 的一致性必须自己保证。

