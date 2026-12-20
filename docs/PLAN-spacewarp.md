# WiVRn 半帧率与 Application SpaceWarp（`XR_FB_space_warp`）实现计划

> 代码事实基于当前分支 `main`（`f3c19410`，含 `client/scenes/stream.cpp` 本地未提交修改）。
> 开工前请在实际检出的版本上重新核对文中提到的文件、行号与行为，若不一致以代码为准并更新本文件。
>
> **进度与交接（2026-12-19 更新）：** 当前实现状态、文件清单、构建/测试矩阵与 Quest 3 实机测试流程见 [`docs/spacewarp/PROGRESS.md`](spacewarp/PROGRESS.md)，独立审计记录见 [`docs/spacewarp/99-verification-log.md`](spacewarp/99-verification-log.md)。阶段 0–2 与阶段 3 服务端（IPC + mock）软件部分已完成并通过验证；实机测试与 DXVK 补丁尚未开始。DXVK 补丁将合并到 `/home/yuzu/项目/vrchat-dfr-linux`，并直接在 VRChat 上测试（实测 VRChat 不会因修改版 DXVK 触发 EAC）。
> 已核实的代码事实（补充 §2.1）：
> - 服务端 `server/CMakeLists.txt:55` 开启 `XRT_FEATURE_OPENXR_LAYER_DEPTH ON`（`build-server/CMakeCache.txt` 与生成的 `xrt_config_build.h:94` 已确认）。之后 Monado 会把应用提交的 `XR_KHR_composition_layer_depth` 作为 `XRT_LAYER_PROJECTION_DEPTH` 交给 WiVRn compositor。
> - 深度编解码 `common/spacewarp_codec.{h,cpp}`（`zlib_med_bs`：MED 预测 + zigzag + 字节平面拆分 + raw deflate level 1）通过 `ZLIB::ZLIB` 链接，主机与 Android NDK 均可构建。可选 LZ4 仅在存在 `external/lz4` 时启用。
> - 主机实测（每眼 384×384，12 bit）：
>
> | 场景 | 压缩后 | 压缩比 | shard 数 | 码率 | 编码 / 解码 |
> |---|---|---|---|---|---|
> | 室内 | 11.8 KB | 50× | 9 | 4.2 Mbps @45 fps | 0.37 / 0.38 ms |
> | VR 人群 | 49.9 KB | 11.8× | 37 | 18 Mbps @45 fps | — |
> | 噪声最坏情况 | 224 KB | — | 165 | 81 Mbps | — |
>
> - 协议：新增 `headset_info_packet::space_warp` 与 `to_headset::spacewarp_data_shard`，最大 UDP 数据报 1412 B，`protocol_version = 0xb04c9192c73e9108`。服务端、dashboard 与 APK 必须同源构建。

---

## 1. 背景与目标

### 1.1 背景

WiVRn 目前在设置中提供了一个名为 **Application SpaceWarp** 的开关（`fps_divider = 2`），但实际上**只降低了服务端渲染与视频编码帧率**，并未接入 OpenXR 的 `XR_FB_space_warp` 扩展，也未向头显运行时提交 Motion Vector 与 Depth。同时，本仓库针对 Quest 3 新增的低延迟优化（`late_frame_selection`、`late_latch`）在半帧率模式下会产生直接冲突。

结合**外置眼追注视点串流**（已大幅节省网络码率与编码开销）以及 **DXVK 侧提取深度/运动矢量**（参考社区在 DXVK 侧为 VRChat 实现注视点渲染的思路），本计划旨在：

1. 解除现有低延迟改进对半帧率提交节拍的阻碍；
2. 在客户端接入真正的 OpenXR **`XR_FB_space_warp`** 扩展（兼容 Meta Quest 3 与 PICO 4 / 4 Ultra 等支持该扩展的头显运行时）；
3. 通过**低分辨率、非视频硬解的轻量传输通道**将 Depth / Motion Vector 从 PC 传至头显，避开移动 SoC 硬件视频解码器（VPU）的并发路数、吞吐与 YUV 4:2:0 有损压缩瓶颈；
4. 通过 **DXVK 侧抓取 Depth + 相机位姿解析 3D Motion Vector**（并预留原生 MV / 残差光流扩展），让 VRChat 等不主动提交 OpenXR MV/Depth 的 PCVR 游戏也能跑起高质量的头显端空间扭曲。

### 1.2 非目标（初期阶段）

- 不额外新增全分辨率 MediaCodec（H.264/HEVC/AV1）视频硬解通道来传输 MV / Depth。
- 不在阶段 0–3 强行反推 Unity Forward + MSAA 游戏的 Skinned Mesh 逐骨骼运动矢量。
- 不破坏 `fps_divider == 1`（满帧率模式）下已调优的 Quest 3 低延迟表现。

---

## 2. 已确认的代码事实与根因分析

### 2.1 代码事实表

| 事实 | 位置 |
|---|---|
| UI 中的 “Application SpaceWarp” 仅切换 `config.fps_divider`（`1` 或 `2`），要求固定刷新率而非 Auto | `client/scenes/gui_settings.cpp`（`##spacewarp`） |
| 服务端仅用 `preferred_refresh_rate / fps_divider` 设置 compositor 渲染帧率，头显刷新率保持不变 | `server/driver/wivrn_session.cpp`、`server/compositor/compositor.cpp` |
| 客户端渲染循环完全没有读取 `config.fps_divider` | `client/scenes/stream.cpp` |
| 客户端未启用 `XR_FB_space_warp` 或 `XR_EXT_frame_synthesis` | `client/application.cpp` |
| Quest 3 (`eureka`) 默认开启 `decoder_low_latency`、`nonblocking_gpu_query`、`late_frame_selection`、`late_latch_*`、`boost_thread_priority` | `client/hmd_traits.cpp` |
| PICO 默认 `discard_frame = false`（不支持连续两次 `xrBeginFrame` 丢帧），且未开启上述 Quest 3 低延迟选项 | `client/hmd_traits.cpp` |
| 客户端目前最多同时运行 3 路解码器：`decoder_count = view_count + 1`（左眼、右眼、可选 Alpha） | `client/scenes/stream.h` |
| 服务端 `layer_squasher` 已有读取 OpenXR 深度层（`XRT_LAYER_PROJECTION_DEPTH`）的代码基础 | `server/compositor/layer_squasher.cpp` |

### 2.2 现有低延迟改进对半帧率 / 空间扭曲的阻碍

#### 阻碍 1：`late_frame_selection` 彻底绕过了 `discard_frame`（最直接）

在 `client/scenes/stream.cpp` 中：

- **原版 WiVRn（`late_frame_selection == false`）**：
  当服务端半帧率推流、当前 vsync 没有新解码帧（`times_displayed >= 2`）且 GUI 不可交互时，`should_render()` 返回 `false`，跳过渲染与 `xrEndFrame()`。下一次循环再次调用 `xrBeginFrame()` 时，OpenXR 运行时将上一帧显式丢弃（discard），感知到客户端处于半帧率状态。
- **开启 `late_frame_selection` 后（Quest 3 默认）**：
  ```cpp
  const bool late_selection = application::get_hmd_traits().late_frame_selection and swapchain;
  ...
  bool render_frame = late_selection or should_render();
  ```
  由于先 `swapchain.acquire()` 后选帧，为避免 Quest 上释放未渲染图像导致画面闪烁（commit `3076f871`），遇到重复帧时直接绕过了 `should_render()`，照常重新 defoveate 渲染并调用 `xrEndFrame()` 提交。
- **后果**：
  1. 头显 OpenXR 运行时看到的是**满刷新率、0 丢帧**的有效提交流，不会识别客户端处于半帧率状态；
  2. 重复帧带着相同的画面与旧姿态被反复渲染提交，浪费一半客户端 GPU defoveate 开销；
  3. 即便后续接入 `XR_FB_space_warp`，AppSW 同样要求客户端以**真正的半帧率**（每 2 个 vsync 提交 1 帧）调用 `xrEndFrame()`，满帧率重复提交会直接破坏 AppSW 的帧合成节拍。

#### 阻碍 2：`late_latch` 固定按单倍刷新周期对齐，与半帧率节拍冲突

在 `client/scenes/stream.cpp`（`before_wait_frame()` / `late_latch_begin_frame()` / `late_latch_end_frame()`）中：

1. **只用标称单倍周期 `display_time_period`，未按实际步长匹配**：
   - `lead = compositor_margin(9ms) + work_p99 + safety(1.5ms) + extra_safety(初始2ms, 上限8ms)`
   - `target = ((now + lead - phase + period - 1) / period) * period + phase`
   - `wake_up = target - lead`，因此休眠时长始终 `< 1 * predictedDisplayPeriod`。
   - 虽然 `render()` 计算了实际步长 `real_display_period = predictedDisplayTime - last_display_time`，但仅用于打 `skipped_frame` 日志，未参与休眠计算。
2. **半帧率下 `slot_rejected` 会 100% 误触发**：
   一旦头显运行时（例如启用 `XR_FB_space_warp` 后，或运行时主动节流）按每 2 个 vsync 返回一次 `xrWaitFrame()`（`predictedDisplayTime` 每次步进 `2 * period`），`before_wait_frame()` 仍瞄准中间那个单倍 vsync 槽，导致 `predictedDisplayTime > target + period / 2` 持续成立 → 触发 panic 路径把 `extra_safety` 推到上限 `8ms`，且无法对齐到真实的半帧率提交窗口。
3. **Compositor 时间余量偏紧**：
   `late_latch_compositor_margin_us = 9000` 是按普通旋转 ATW 调优的极限值；启用 AppSW 后头显 compositor 需要额外时间运行光流/空间扭曲合成，过紧的提交窗口可能导致合成超时或退化。

#### 无阻碍的低延迟项

`decoder_low_latency`、`nonblocking_gpu_query`、`boost_thread_priority` 均不影响 OpenXR 提交节拍，在半帧率 + AppSW 下保持开启即可。

### 2.3 头显端运行时的现实能力边界

- **Meta Quest 3 & PICO 4 / 4 Ultra**：两者在 OpenXR 层都支持 **`XR_FB_space_warp`**（新引擎也在对接标准化的 `XR_EXT_frame_synthesis`），且**都需要应用显式提交 Motion Vector Swapchain 和 Depth Swapchain** 才会进行 6DoF 空间扭曲合成；若不提交，运行时默认只做 ATW（纯旋转时间扭曲）。
- **为什么不走额外硬件视频解码器（MediaCodec）传 MV / Depth**：
  1. 移动 SoC 的 VPU 有并发实例数、总宏块吞吐与多路同步尾延迟上限；
  2. 视频硬解输出 YUV 4:2:0 有损压缩：Depth 边缘会产生振铃/中间值“飞点”导致严重重投影撕裂，MV 的色度降采样会丢失 3/4 空间分辨率。
- **为什么注视点 + 半帧率下反而有充足余力**：
  `XR_FB_space_warp` 规范推荐的 MV / Depth 分辨率（`recommendedMotionVectorImageRectWidth/Height`）通常只有彩图边长的 **~1/4**（单眼约 `300–512px`，面积仅 1/16），且在半帧率下仅需 `45 / 60 fps`。直接用轻量量化 + 无损/快速压缩（如 LZ4/Zstd）走数据包传输并由 Vulkan 上传即可，**完全不占 MediaCodec 通道**，带宽约几到十几 Mbps，注视点串流省下的带宽绰绰有余。

---

## 3. 目标架构与关键设计

### 3.1 总体数据流

```
[PCVR 游戏 (如 VRChat)]
    │
    ├── 路径 A (原生 OpenXR 深度): XR_KHR_composition_layer_depth ──┐
    └── 路径 B (DX11/DX12 游戏): DXVK 抓取主 Depth (+可选 TAA/DLSS MV)
            │  1/4 边长下采样 + 共享内存 / Vulkan External Memory
            ▼
[WiVRn Server (compositor)]
    │  1. 彩图路径：foveate() → 现有 2 路视频编码 (左/右眼, 半帧率)
    │  2. AppSW 辅助路径 (半帧率, 低分辨率 ~1/4 边长):
    │     - 若有游戏原生 MV → 转换到 AppSW 坐标系
    │     - 若无原生 MV → Compute Shader 用 Depth + (prevPose, curPose) 解析计算 3D 相机 MV
    │     - [可选进阶] Depth 引导的残差光流补齐动态物体 MV
    │     - 打包量化 Depth (fp16/u16) + MV (fp16/snorm16) + LZ4/Zstd 压缩
    ▼
[网络传输 (与 color frame_idx 绑定)]
    │  - 现有 UDP 视频流分片：彩图 (左/右/Alpha)
    │  - 新增辅助数据分片（如 spacewarp_data_shard）：低分辨率 Depth + MV + nearZ/farZ/appSpaceDeltaPose
    ▼
[WiVRn Client (Quest 3 / PICO)]
    │  1. 彩图路径：现有 MediaCodec 硬解 → defoveate 到线性投影 Color Swapchain
    │  2. AppSW 路径：CPU/GPU 解压上传到低分辨率 MV Swapchain (RGBA16F) & Depth Swapchain (D16/D32F)
    │  3. OpenXR 提交 (半帧率节拍):
    │     - XrCompositionLayerProjectionView.next → XrCompositionLayerSpaceWarpInfoFB
    │     - 头显 OpenXR 运行时按 2x 刷新率合成中间帧
```

### 3.2 OpenXR `XR_FB_space_warp` 关键规范要求

实现客户端前需严格核对以下规范项（以实际头文件 `openxr/openxr.h` 为准）：

1. **扩展检查与属性查询**：
   - 启用 `XR_FB_SPACE_WARP_EXTENSION_NAME`；
   - `xrGetSystemProperties` 链入 `XrSystemSpaceWarpPropertiesFB`，读取：
     - `recommendedMotionVectorImageRectWidth`
     - `recommendedMotionVectorImageRectHeight`
2. **Swapchain 格式与维度**：
   - Motion Vector Swapchain：`VK_FORMAT_R16G16B16A16_SFLOAT`（`arraySize = 2`，左右眼纹理数组，宽/高采用运行时推荐尺寸）；
   - Depth Swapchain：`VK_FORMAT_D32_SFLOAT` 或 `VK_FORMAT_D16_UNORM`（需检查 `xrEnumerateSwapchainFormats`，同样采用 `arraySize = 2` 与推荐尺寸）。
   - 注意用途标志：`XR_SWAPCHAIN_USAGE_SAMPLED_BIT` + `XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT` / `XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT` / `XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT`（若用 Compute Shader / Transfer 写入，需核实运行时对 `TRANSFER_DST` / `UNORDERED_ACCESS` 的支持；若不支持 `TRANSFER_DST`，改用全屏三角片渲染 Pass 写入 Color/Depth Attachment 最稳妥）。
3. **每帧提交结构 (`XrCompositionLayerSpaceWarpInfoFB`)**：
   挂在每个 `XrCompositionLayerProjectionView::next` 链上：
   - `layerFlags`：常规为 `0`；发生场景切换/传送/丢帧不连续时置 `XR_COMPOSITION_LAYER_SPACE_WARP_INFO_FRAME_SKIP_BIT_FB`，防止运行时基于错误历史帧插出严重撕裂。
   - `motionVectorSubImage`、`depthSubImage`：对应左右眼 `imageArrayIndex` 与 `imageRect`。
   - `appSpaceDeltaPose`：本帧相对于上一帧应用参考空间的刚体变换（若 WiVRn 使用固定 `xr::spaces::world` 且未发生 recenter，通常为单位位姿；发生 recenter 时需传入差值或置 `FRAME_SKIP_BIT`）。
   - `minDepth` / `maxDepth`：通常为 `0.0f` / `1.0f`。
   - `nearZ` / `farZ`：**必须与 Depth Swapchain 中深度值的投影映射严格一致**（注意：Unity / DX11 常用 Reversed-Z，若上传前统一转换为标准正向非反转深度或按 OpenXR `nearZ > farZ` 约定传入，务必实测验证 Quest 3 运行时是否支持 Reversed-Z，建议统一在导出阶段转为标准 `nearZ < farZ` 的 `[0, 1]` 深度以减少兼容性风险）。
4. **Motion Vector 数值定义**：
   `XR_FB_space_warp` 的 MV 定义为**当前像素在上一帧 NDC/屏幕空间中的位置减去当前帧位置**（即从当前帧指向对应上一帧位置的三维位移，具体符号与归一化范围以 Meta 官方 `XR_FB_space_warp` 规范为准，需在阶段 1 用实测旋转/平移靶标验证符号正反！）。

### 3.3 特别注意：与注视点编码（Foveation）的坐标系对齐

这是 WiVRn 独有的关键细节：
- **彩图**：PC 端经过非线性 foveation 压缩，头显端 `defoveator` 将其还原为**线性投影空间**写入 `swapchain`。
- **MV & Depth**：AppSW 要求 MV 和 Depth 与最终提交的 **Color Swapchain 处于相同的线性投影空间**（覆盖 `layer_view[view].subImage.imageRect` 和对应的 `fov[view]`）。因此 **Depth / MV 不要做 foveation 扭曲**，直接在线性空间下采样为低分辨率即可。
- **与 `XR_META_foveation_eye_tracked` 裁剪 FOV 模式的交互**：
  本分支支持眼追动态裁剪 FOV（`foveation_center.is_cropped()`）。如果裁剪 FOV 导致左右眼 `fov[view]` 逐帧变化，服务端提取/计算 Depth 与 MV 时必须使用与该帧彩图**完全相同的 `fov[view]`（以及渲染视口区域）**，否则 Depth/MV 与彩图的视场角错位会导致整个画面重投影错乱。**建议阶段 1–3 先在非裁剪 FOV 模式下验证，再适配裁剪 FOV。**

### 3.4 传输数据量与压缩估算

假设推荐尺寸为单眼 `384 × 384`，双目共 `2 × 384 × 384 ≈ 295k` 像素，帧率 `45 fps`：

| 数据项 | 传输格式（建议） | 原始大小/帧 | 原始速率 @45fps | 压缩后估算 (LZ4/Zstd) |
|---|---|---|---|---|
| Depth（单通道） | `uint16`（非线性或量化对数深度） | ~590 KB | ~212 Mbps | ~3–8 Mbps（深度图空间高度平滑，量化差分后压缩率极高） |
| MV（阶段 1–2：纯相机解析） | **无需传输！** 仅传 Depth + Pose，客户端即可用 Shader 现场算出精确相机 3D MV | **0 KB** | **0 Mbps** | **0 Mbps** |
| MV（阶段 4：含动态物体） | 2 通道或 3 通道 `int16/fp16`（或仅传残差 MV） | ~1.18 MB | ~425 Mbps | ~5–15 Mbps（残差 MV 大部分区域为 0，极易压缩） |

> **核心优化洞察**：在**只需要静态世界 + 6DoF 头部平移**（阶段 2–3）时，**甚至不需要在网络上传输 Motion Vector！**
> 服务端只需传 **低分辨率 Depth**（加 `nearZ/farZ`），客户端手头本来就有本帧与上一帧的 `pose[view]` 和 `fov[view]`，可以直接在客户端 Vulkan Compute/Fragment Shader 里现场把 Depth 转换成精确的 3D Camera Motion Vector 并写入 MV Swapchain！
> 这样网络开销只有一路压缩后的 1/4 分辨率深度图（几 Mbps），延迟和带宽成本几乎可以忽略。

---

## 4. 分阶段实施计划

每个阶段均可独立验证，完成后再进入下一阶段。

### 阶段 0：修复半帧率（`fps_divider > 1`）与现有低延迟优化的冲突

**目标**：让 `fps_divider == 2` 时客户端以真正的半帧率节拍运行，不再被 `late_frame_selection` 和 `late_latch` 破坏。

1. **`client/scenes/stream.cpp`（`late_frame_selection`）**：
   - 当 `application::get_config().fps_divider > 1` 时，令 `late_selection = false`（回退到 `should_render()` + `discard_frame` 路径），避免对重复帧做无意义的 defoveate 渲染和重复 `xrEndFrame()`。
   - 核查未提交 diff 中 `begin_frame` 前后的 `ensure_swapchain` / `foveation_center.update` 逻辑，确保 `should_render() == false` 跳过渲染时不会破坏状态或触发 Quest 闪烁。
2. **`client/scenes/stream.cpp`（`late_latch`）**：
   - **第一步（保守可用）**：当 `fps_divider > 1` 时在 `before_wait_frame()` 中直接 `return`（禁用 `late_latch`），确认半帧率下 `skipped` / `rejected` 与运行时节拍正常。
   - **第二步（可选恢复低延迟）**：若要在半帧率下重新启用 `late_latch`，将网格步长改为 `const XrDuration step = period * fps_divider`，并基于上次**实际提交帧**的 `last_submitted_display_time` 推导半帧率相位，同时为 AppSW 预留更高的 `compositor_margin`（独立可调属性如 `debug.wivrn.spacewarp_compositor_margin_us`）。

**验收**：
- `fps_divider == 1` 行为与当前完全一致。
- `fps_divider == 2` 时，客户端 GPU 耗时减半，Quest 3 统计中客户端实际提交帧率为屏幕刷新率的一半，无闪烁或卡顿，日志不再出现 `extra_safety` 飙升到 8000us。

---

### 阶段 1：客户端打通 `XR_FB_space_warp` 管线（零服务端协议改动，本地合成验证）

**目标**：先不改网络协议和 DXVK，仅在客户端把 `XR_FB_space_warp` 完整跑通，验证 Quest 3 运行时能真正触发 AppSW 补帧，并校准 MV 坐标系符号。

1. **`client/application.cpp` / `client/xr/system.h/.cpp`**：
   - 在可选扩展列表中加入 `XR_FB_SPACE_WARP_EXTENSION_NAME`；
   - 在 `xr::system` 中查询 `XrSystemSpaceWarpPropertiesFB`，记录支持标志和推荐 MV/Depth 尺寸。
2. **`client/xr/swapchain.h/.cpp` 与 `client/scene.h/.cpp`**：
   - 支持创建 `R16G16B16A16_SFLOAT` 的 MV Swapchain 和运行时支持的 Depth Swapchain（优先 `D32_SFLOAT` / `D16_UNORM`）；
   - 在 `scene::layer` 中增加可选的 `std::array<XrCompositionLayerSpaceWarpInfoFB, max_views> space_warp`，在 `scene::render_end()` 中将其链接到 `color_views[i].next`（注意与现有 `depth_views` 链表共存，不覆盖原有 `next` 指针）。
3. **客户端本地测试 Shader（用于验证 AppSW 与符号校准）**：
   - 在 `fps_divider == 2` 且支持 `XR_FB_space_warp` 时，写一个简单的 Vulkan Shader：
     - 填入常量深度（例如假设所有像素位于固定距离 2.0m），
     - 根据上一帧与本帧的 `pose[view]` / `fov[view]` 计算 3D Camera Motion Vector 写入 MV Swapchain，
     - 同步设置 `appSpaceDeltaPose = identity`、`nearZ` / `farZ`（首帧或跳帧时置 `XR_COMPOSITION_LAYER_SPACE_WARP_INFO_FRAME_SKIP_BIT_FB`）。
4. **实测验证**：
   - 在 Quest 3 上开启 `fps_divider = 2`（如 45→90Hz 或 60→120Hz），左右快速平移头部和缓慢摇头，通过 OVR Metrics Tool 观察 AppSW 是否真正激活，检查近景/远景重投影方向是否正确（借此 100% 确认 MV 的 X/Y/Z 符号与归一化公式，避免后面排错时把符号错当成深度错）。

**验收**：
- Quest 3 OVR Metrics Tool 确认 AppSW 生效且以半帧率输入合成满刷新率输出；
- 头部平移时 2m 处的静态物体画面平滑无反向撕裂（证明 MV 坐标符号完全正确）；
- 关闭 `fps_divider == 2` 或切换场景/切出 GUI 时能干净退出 AppSW，无崩溃或残留错帧。

---

### 阶段 2：服务端接入真实 Depth + 轻量传输协议（先用原生 OpenXR Depth 验证端到端）

**目标**：在不动 DXVK 的情况下，用支持 `XR_KHR_composition_layer_depth` 的 OpenXR 测试应用/游戏，端到端打通“PC 深度图 → 轻量压缩传输 → 头显客户端 Shader 生成 3D MV → `XR_FB_space_warp`”。

1. **服务端深度下采样（`server/compositor/`）**：
   - 在 `layer_squasher` / `compositor` 中检测应用是否提交了 `XRT_LAYER_PROJECTION_DEPTH`；
   - 若处于 `fps_divider > 1` 且客户端支持 `XR_FB_space_warp`，用 Compute Shader 将左右眼深度图下采样到客户端上报的 `recommendedMotionVectorImageRectWidth × Height`（使用合适滤波器，避免边缘混合深度，例如 nearest 或 min/max depth），并统一转换为标准非反转 `uint16`（或 `fp16`）深度缓冲区，配合 `nearZ`/`farZ` 异步回读到 CPU 缓冲（或走 staging buffer 双缓冲避免卡住渲染管线）。
2. **协议扩展（`common/wivrn_packets.h`）**：
   - 在 `from_headset::headset_info_packet` 中上报头显是否支持 `XR_FB_space_warp` 及推荐 MV/Depth 尺寸；
   - 新增辅助流分片包（例如 `to_headset::depth_data_shard` 或 `spacewarp_data_shard`），包含：
     - `frame_idx`（与视频帧严格对齐）
     - `width`, `height`, `near_z`, `far_z`, `flags`（如 `has_motion_vectors`, `compression_type`）
     - `shard_idx`, `total_shards`, `payload`（LZ4/Zstd 压缩后的深度数据）
   - 若某帧的深度包丢包/晚到，客户端不阻塞视频帧显示，直接回退为 `FRAME_SKIP_BIT` 或上一帧/常量深度，保证绝不拖垮主画面延迟。
3. **客户端集成**：
   - 收到与当前选中 `frame_idx` 匹配的深度帧后，解压并上传到 Vulkan staging texture；
   - 阶段 1 写好的客户端 Shader 从“固定 2m 深度”切换为**采样真实深度图 + 前后帧 `pose`/`fov` 计算精确 3D 相机 MV**，并同时输出到 Depth Swapchain 和 MV Swapchain。

**验收**：
- 使用提交 OpenXR Depth 的测试程序/游戏，在 Quest 3 上 45→90Hz 时，不同景深的近景与远景物体在头部 6DoF 平移时均呈现准确的视差补帧，无前景/背景撕裂；
- 记录端到端额外延迟、网络带宽增量（预期 < 10 Mbps）与头显端 CPU/GPU 开销。

---

### 阶段 3：DXVK 侧 Depth 提取（面向 VRChat 等 DX11 游戏）

**目标**：让不提交 OpenXR 深度层的 DX11 VR 游戏（以 VRChat 为例）也能把深度图送进阶段 2 的服务端管线。

**实现位置（2026-12-19 决定）**：主要目标是 VRChat，因此 DXVK 侧补丁合并到已有的 `vrchat-dfr-linux` 项目（`/home/yuzu/项目/vrchat-dfr-linux`），作为 `patches/dxvk/` 补丁序列中的新补丁，与注视点 VRS 补丁放在一起，复用其 `Z:\dev\shm` 共享内存代码和 VRChat 主场景 Pass 识别，不再单独维护 DXVK fork。详见 [`spacewarp/03-stage3-dxvk-ipc-design.md`](spacewarp/03-stage3-dxvk-ipc-design.md) §6。

1. **DXVK 深度识别与下采样**：
   - 参考社区 DXVK VRChat VRS/注视点渲染补丁识别主场景 RenderPass 的方式，在 DXVK 中定位左右眼主场景 Depth-Stencil 纹理（进入后处理/UI 之前）；
   - 通过 Compute Shader 下采样到目标低分辨率（例如 `384×384`），同时处理 Unity Reversed-Z 转换（需实测确认 VRChat 的 `nearZ`/`farZ` 及反转 Z 约定）；
   - 导出方式二选一（按实现简洁度评估）：
     - **方案 A（推荐，解耦最好）**：通过共享内存 / Vulkan External Memory（DMA-BUF fd + Unix domain socket）将下采样后的低分辨率 Depth + 帧序号/时间戳发给 WiVRn 服务端旁路接收模块（类似 `docs/PLAN-external-gaze-foveation.md` 的解耦设计，不污染 OpenXR/xrizer 层）；
     - **方案 B**：通过 xrizer / OpenComposite 注入到标准 `XR_KHR_composition_layer_depth` 层。
2. **帧对齐**：
   - 通过渲染提交序号或 `CLOCK_MONOTONIC` 时间戳将 DXVK 导出的深度图与 WiVRn compositor 当前帧匹配；若匹配超时则丢弃并触发客户端 `FRAME_SKIP_BIT`。

**验收**：
- VRChat 45→90Hz（或 60→120Hz）下，头部 6DoF 移动、转身、近距离观察房间和静态场景时，画面顺滑且无明显轮廓撕裂；
- 对比开启/关闭 Depth 传输时的 PC GPU 占用、网络码率和端到端延迟。

---

### 阶段 4（可选进阶）：补齐动态物体 Motion Vector

完成阶段 3 后，静态世界与 6DoF 头部运动已经实现高精度 AppSW；若需进一步让快速移动的动态物体（如 VRChat 中挥动的手臂/他人 Avatar）也享受平滑插帧，可按游戏类型二选一推进：

- **路径 4a（原生 MV 直通）**：针对开启 TAA / DLSS / FSR2 的游戏，在 DXVK / Upscaler Hook 层直接抓取游戏引擎渲染好的屏幕空间 Motion Vector，与 Depth 一起下采样压缩传给头显。
- **路径 4b（Depth 引导的残差光流）**：针对 VRChat 等无原生 MV 游戏，在 PC 端（NVIDIA Optical Flow SDK / Vulkan Optical Flow）或头显端，先用真实 Depth + Pose 将上一帧彩图重投影对齐到当前帧（100% 消除背景和头部运动），再仅对残差计算低分辨率光流，叠加到相机 3D MV 上。

---

## 5. 关键风险与避坑清单

| 风险点 | 说明与应对 |
|---|---|
| **MV 坐标约定与符号错误** | 不同引擎/规范对 NDC Y 轴方向、前后帧相减顺序、深度归一化方向有差异。**务必在阶段 1 先用固定平面深度 + 头部纯平移把符号验对**，再引入真实深度图。 |
| **Unity Reversed-Z 与 `nearZ`/`farZ`** | Unity/DX11 通常使用 Reversed-Z（近为 1，远为 0）甚至无限远裁剪面（`farZ = ∞`）。应在导出前统一做一次明确映射（或按规范核实 `XR_FB_space_warp` 对 Reversed-Z 的支持），避免深度全压在 0 或 1 附近导致 16-bit 精度耗尽。 |
| **裁剪 FOV（`XR_META_foveation_eye_tracked`）** | 眼追动态裁剪 FOV 时 `fov[view]` 每帧变化，Depth/MV 必须与彩图完全同视口、同 `fov`。初期建议先关掉裁剪 FOV 跑通，再做适配。 |
| **Quest 3 Swapchain Usage 限制** | Quest 运行时可能不允许对 `XR_FB_space_warp` 的 Depth/MV Swapchain 直接使用 `VK_IMAGE_USAGE_STORAGE_BIT` 或 `TRANSFER_DST`。若创建失败，客户端统一用普通 Graphics RenderPass（全屏三角形）写入 Color/Depth Attachment。 |
| **AppSW 帧连续性与 `FRAME_SKIP_BIT`** | 切图、瞬移、recenter、丢包、GUI 弹出或首帧时，若不设 `XR_COMPOSITION_LAYER_SPACE_WARP_INFO_FRAME_SKIP_BIT_FB`，运行时会产生整屏拉丝鬼影。需把所有不连续事件统一收敛到该标志位。 |
| **VRChat EAC 兼容性** | DXVK 运行在 Proton/Wine 图形翻译层。用户 2026-12-19 实测：使用 `vrchat-dfr-linux` 修改版 DXVK 运行 VRChat 不会触发 EAC，因此直接在 VRChat 上开发和测试，不再先用无 EAC 的 DX11 应用过渡。VRChat / EAC 更新后需重新确认；回退方法是切回原版 Proton 或关闭 `external-depth`。 |
| **PICO 兼容性差异** | PICO 默认 `discard_frame = false`；若后续在 PICO 上验证 `XR_FB_space_warp`，需实测 PICO 运行时在启用 AppSW 后是否自动将 `xrWaitFrame` 节流到半帧率，还是同样要求应用跳过一半帧的提交。 |

---

## 6. 实测记录（待开工后填写）

> **软件状态（2026-12-19，Wave 3C 审计后）：**
>
> | 阶段 | 状态 |
> |---|---|
> | 阶段 0 | 已实现并真机验证（2026-12-19，含 `VSnc=2` 运行时节流防 `DiscardFrame` 修复） |
> | 阶段 1 | 已实现并真机验证（2026-12-19，Quest 3 默认 `spacewarp_mv_flip = 2`） |
> | 阶段 2 | 端到端已实现并验证（服务端采集/压缩/分片 + 客户端非阻塞接收/解码/真实深度 MV） |
> | 阶段 3 服务端 | IPC 接收端与 `tools/mock_external_depth.py` 已实现并验证 |
> | 阶段 3 DXVK 补丁 | 已实现（2026-12-19，`vrchat-dfr-linux` 补丁 0003/0004，未提交），Wine 下端到端测试通过；VRChat 实测待做；裁剪面自动检测暂不做，VRChat 中开启“近裁剪面强制 1 mm”选项，补丁默认近平面 0.001 m 与之对应 |
> | 阶段 4 | 推迟 |
>
> 全部 5 个构建树、`./gradlew assembleDebug --offline` 与 4 个测试套件均通过。以下实机数据仍待填写，测试步骤见 [`spacewarp/PROGRESS.md`](spacewarp/PROGRESS.md) §6。

### 6.1 基线与阶段 0（修复半帧率冲突）

- 设备 / 系统版本：Meta Quest 3（`192.168.1.48:5555`）
- 刷新率与半帧率配置（如 90Hz / 45fps）：实测 90Hz → 45fps 与 120Hz → 60fps（`VSnc=2`）
- 关闭 `late_frame_selection` & `late_latch` 前后对比（客户端 GPU 耗时、`skipped`/`rejected`、画面观感）：
  - 满帧基线（`fps_divider = 1`, 90Hz）：`late latch` 正常运行，`encode 3.4ms, decode 5.2ms, network 2.5ms, m2p 62.6ms`。
  - 开启 `fps_divider = 2`：正确打印 `Half-rate mode enabled (fps_divider=2): disabling late_frame_selection and late_latch`，无 `extra_safety` 飙升。
  - 修复 `VSnc=2` 节拍冲突：检测到运行时已将 `xrWaitFrame()` 节流到半帧率（`runtime_throttled=true`）时保留提交与 `late_selection`，彻底消除 `FrameSync: DiscardFrame`；实测稳态 `FPS=60/120, Tear=0, Early=0, Stale=0, VSnc=2, ASW=120, Type=App, E=0.000/0.250, D=0.000/0.000`。

### 6.2 阶段 1（Quest 3 `XR_FB_space_warp` 查询结果）

- `XR_FB_space_warp` 支持情况：支持（`version 2`），真机已激活 `ASW=90/120, Type=App, VSnc=2`
- `recommendedMotionVectorImageRectWidth × Height`：`420 × 440`
- 支持的 MV / Depth Swapchain 格式：`MV = VK_FORMAT_R16G16B16A16_SFLOAT`（3 张），`Depth = VK_FORMAT_D32_SFLOAT`（3 张）
- MV 坐标系符号实测结论：**`(+dx, -dy, +dz)`（OpenGL +Y 朝上，NDC 差值 `cur_ndc - prev_ndc`，即 `spacewarp_mv_flip = 2`）**；已固化为 [hmd_traits.h](file:///home/yuzu/Android/WiVRn/client/hmd_traits.h#L70) 默认值。

### 6.3 阶段 2–3（真实 Depth 传输与端到端表现）

- 主机端参考数据：
  - 码率与每帧大小：同本文顶部的表格；
  - 服务端每帧 CPU 编码：0.36 ms（room）至 2.14 ms（噪声）；
  - 每眼深度默认上限 384（`WIVRN_SPACEWARP_MAX_DEPTH_DIM`）。
- Quest 3 真机 Mock 端到端实测（`2026-12-19`，`384×384 12b zlib_med_bs`，`60/120 Hz`, `VSnc=2`，`/dev/shm/wivrn_ext_depth` `4,194,688 B`）：
  - **压缩算法与实际平均单帧大小 / 带宽**：`boxes` 约 `5,795 B`（5 分片/帧，≈ 2.8 Mbps @60fps）；`ramp` 压力场景约 `89,906 B`（67 分片/帧，≈ 43 Mbps @60fps，因 `log2` 线性斜坡存在非周期量化残差）。
  - **Debug APK 解码优化前后对比**（详见 [`spacewarp/08-pre-validation-fixes.md`](spacewarp/08-pre-validation-fixes.md) §8）：
    - 优化前（`spacewarp_codec.cpp` `-O0`）：Quest 3 解码 ~28.7 ms/帧，`real=0, missing=560, queue_drop=251, CPU%=0.80, ASW=0`（13 个 discontinuity marker 仍精确命中，证明 `frame_idx` 对齐正常）。
    - 优化后（强制 `-O3` + 热循环展开 + 向量化 `boxes`）：
      - `boxes`（`65 fps`，10 s）：**`601/601` 帧命中真实深度**（启动仅 1 个 `missing`），`avg_decode_us = 2912`（**2.91 ms**），`dup=0, invalid=0, stale=0, failed=0, evicted=0, queue_drop=0`，`VrApi`: `FPS=60/120–61/120, ASW=117–121, Early=0, Stale=0, App=4.00–4.18ms, GPU%=0.53–0.54, CPU%=0.48–0.53`；停止 mock 后 200 ms 超时干净回退至 `idle=600`。
      - `ramp`（`65 fps`，5 s 压力）：**`300/300` 帧命中真实深度**，`+20,112` 分片，推算单帧平均解码 ≈ **4.96 ms**，`queue_drop=0`，`ASW=116–121`。
- PC 端下采样 + 压缩耗时（ms）：主机编码参考 `0.36–2.14 ms`（VRChat 实测待填）。
- 头显端解压 + Shader 耗时（ms）：解码实测 `2.91 ms`（`boxes`）/ `~4.96 ms`（`ramp`），`App` 较空载仅增 `~0.1 ms`、`GPU%` 增 `~0.01`。
- 6DoF 平移 / 动态物体主观观感与伪影记录：Mock 通路已打通；VRChat 实测待填。
