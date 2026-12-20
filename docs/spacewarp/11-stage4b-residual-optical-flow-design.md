# 阶段 4b 设计：深度引导的残差光流（运动物体 Motion Vector）

> **状态：** 设计稿（`2026-12-19`）；`2026-12-20` 改为 FFX 光流、全分辨率，4b.1 已实现并在 VRChat 中实测（§11）；4b.2 已实现并通过离线测试，待真机验证（§12）
> **索引：** [PROGRESS.md](PROGRESS.md) | **总计划：** [PLAN-spacewarp.md](../PLAN-spacewarp.md) §阶段 4 路径 4b
> **前置：** 阶段 1–3 已在 Quest 3 + VRChat 实测可用（[10-vrchat-depth-debug-handoff.md](10-vrchat-depth-debug-handoff.md) §10–12）

---

## 1. 背景与目标

阶段 1–3 的 MV 只包含**相机（头部）运动**：客户端用真实深度和前后两帧的 `view_info.pose` 计算每个像素的 `cur_ndc − prev_ndc`。`2026-12-19` 的实测结论：

- 静止场景在头部平移、转动时稳定（WayVR 恒定深度对照测试 + VRChat 真实深度）。
- **会动的东西都有重影**：手、手柄、自己 avatar 跟头走的头发和饰品、别人的 avatar、拖动的 WayVR 窗口。原因是 MV 把它们当成世界中静止的物体，ASW 合成帧里它们停在上一帧的位置。

**目标：** 在不增加延迟、不新增解码器实例的前提下，为 VRChat 这类不提供原生 MV 的游戏补上运动物体的 MV。

**非目标：**
- 插值式帧生成（DLSS FG / FSR3 FG）。它要拿到下一帧才能生成中间帧，至少多一帧延迟，不适合 VR。Quest 的 AppSW 本身就是外推式帧生成，我们只补它缺的运动信息。
- 原生 TAA/DLSS MV 透传（路径 4a）。VRChat 不渲染 MV pass，这条路走不通。
- 完美处理遮挡区域、半透明物体和粒子（光流方案的通病，见 §9）。

---

## 2. 核心思路

```
             PC 服务端（compositor）                                         Quest 客户端
 帧 N 眼睛画面 ──► 全分辨率亮度 ──► 金字塔 ──┐
                                             ├─► FFX 光流 F(N→N-1)（8×8 块，GPU）
 帧 N-1 金字塔（保留）───────────────────────┘          │ 回读（每眼 516×541×4 B）
                                                     ▼
 帧 N 深度（SHM/原生）+ pose(N), pose(N-1) ──► CPU：相机光流 C ──► 残差 R = F − C
                                                     │ 死区 / 置信度 / 限幅 → int8 量化 → zlib
                                                     ▼
                                      spacewarp_flow_shard（与视频、深度同 frame_idx）
                                                     │
                                                     ▼
                         客户端 MV shader：MV = 相机 MV(真实深度) + 双线性上采样(R)
```

要点：

1. **光流在服务端算。** PC 是 RX 7900，算力充裕；头显 GPU 留给解码、合成和 ASW。
2. **光流定义在当前帧网格上，方向为当前帧 → 上一帧**（对当前帧每个块找它在上一帧的位置），正好与 MV 的定义 `cur_ndc − prev_ndc` 一致，无需再反转或重采样。
3. **只发送残差。** 相机运动部分客户端本来就会算，服务端用**与客户端完全相同的深度和位姿**算出相机光流后减掉。静止场景的残差 ≈ 0，压缩后很小，也不会和现有的相机 MV 打架。
4. **光流 GPU pass 不需要深度。** VRChat 的外部深度要等 compositor GPU 工作完成后才在 CPU 上拿到（`compositor.cpp` 的 `try_external_depth` 分支），所以 GPU 上先算完整光流 F（含相机运动），等深度到了再在 CPU 上减掉 C。两条链路互不阻塞。
5. **默认关闭，可随时实时开关。** 光流出错时比不用还糟，第一版的残差只是叠加项，关掉就退回阶段 3 的行为。

---

## 3. 服务端

### 3.1 输入：眼睛画面从哪里拿

`compositor::layer_commit()` 在调用 `foveation.foveate()` 之前已经有：

- `src[view]`：每眼的 `vk::ImageView`。单层快路径直接指向应用的 swapchain 图像，多层时指向 `squasher` 的输出。
- `src_rect[view]`、`src_fov[view]`、`flip_y`、`view_info.pose[view]`。

使用**注视点渲染之前**的图像（`src`），而不是编码用的注视点图像，因为它的像素分布均匀。

**约束：** 快路径下的 `src` 是应用的 swapchain 图像，`layer_commit` 结束后应用就可能重写它。所以**亮度提取必须录在主命令缓冲区里**，和 squasher/foveation 同一次提交；之后的金字塔和匹配只读取我们自己的小图，可以放进单独的异步提交。

### 3.2 GPU pass（`server/compositor/residual_flow.{h,cpp}`，着色器 `shaders/flow_luma.comp` + `shaders/ffx/`）

`2026-12-20` 决定：**光流直接用 FidelityFX FSR3 的 optical flow**，在**全分辨率**亮度上计算。原因是 96² 太粗：现在 384² 的深度已经能看到边缘抖动，而渲染分辨率是每眼 4128×4324。

- FFX 光流按 8×8 像素块输出整数像素位移，全分辨率时每眼 **516×541** 个块。
- FFX 的着色器源码（MIT，SDK `docs/license.md` 的例外清单内）放在 `server/compositor/shaders/ffx/`（来源 commit、改动说明见其中的 `README.md` 和 `LICENSE.md`）。
- 编译不需要 dxc：直接用 glslang 的 HLSL 前端（`-D -e CS --stb 16 --sib 32`），存储图像格式用 `[[spv::format_*]]` 标注。`cmake/CompileGLSL.cmake` 增加了 `.hlsl` 分支。
- 不使用 FFX 的后端框架；调度顺序从 SDK 的 `ffx_opticalflow.cpp` 移植到 `residual_flow::submit()`。

| Pass | 位置 | 输入 → 输出 | 说明 |
|---|---|---|---|
| 亮度提取（`flow_luma.comp`，替代 FFX 的 prepare_luma） | 主 cmd，`foveate()` 之前 | `src[view]`（`src_rect`、`flip_y`）→ `luma[parity][eye]` `R8_UINT`，`src_rect` 原尺寸，补齐到 64 的倍数（边缘复制） | 线性 BT.709 Y 再开方；输出按 Vulkan NDC 方向（y 向下） |
| 亮度金字塔（FFX SPD） | 异步 cmd | mip 0 → mip 1..6 | 一个 pass，64×64 tile |
| 场景切换检测（FFX SCD 直方图 + 散度） | 异步 cmd | mip 0 → `scd_output` | 场景切换后 4 帧光流置零；重置后前 6 帧也置零 |
| 由粗到细搜索（FFX search / filter / scale） | 异步 cmd | 7 层，每层 ±8 搜索 + 3×3 向量中值滤波 + 放大到下一层并在 4 个候选中选 SAD 最小 | 输出 `R16G16_SINT` 每眼 `516×541` |
| 回读 | 异步 cmd | 最后一层 filter 输出 + `scd_output` → host 缓冲（双缓冲） | 每眼 ~1.1 MB |

两套亮度金字塔按帧交替（`parity`），每帧只算当前帧的金字塔。异步部分在编码器启动之后提交到同一个 compositor 队列，等待主 cmd 的 timeline semaphore。上一帧的光流还没算完时，这一帧直接跳过（不重置；结果里的 `prev_frame_idx` 会反映间隔）。

**光流方向：** `pos_prev = pos_cur + v`（当前帧的块在上一帧中的位置）。客户端 MV 约定 `cur_ndc − prev_ndc` 对应 `−v × 2 / 亮度尺寸`。

**置信度：** FFX 不输出置信度。4b.2 先用 FFX 自带的局部搜索回退（level 0 上 SAD 不比零位移好时向量置零）和 3×3 中值滤波；需要时再加双向一致性（同一套 pass 交换输入再跑一次，成本翻倍）。

**光流单位：** GPU 输出为亮度像素（整数，8×8 块）；CPU 残差步骤换算成**当前帧 NDC 中的位移** `cur_ndc − prev_ndc`（与客户端 MV 同一约定，Vulkan NDC，y 向下）：`−v × 2 / 亮度尺寸`。`src_rect` 与 `flip_y` 已在亮度提取时处理。

### 3.3 CPU：减去相机光流

在 `compositor.cpp` 拿到外部深度（`wait_and_try_acquire_frame` 返回 `ok`）或原生深度回读之后：

1. 对每个光流网格点 `(u, v)`，从**将要发给客户端的那份 384×384 深度**中最近邻取样，解码成米（`spacewarp_codec.h` 的 `spacewarp_decode_*` 同一公式）。
2. 用与客户端 `stream_spacewarp.cpp` **相同的数学**（`prev_clip_from_cur_view`，double 精度）算相机光流 `C(u, v)`。所需的 `pose(N-1)` / `fov(N-1)` 由服务端保存上一帧**实际发出**的 `view_info`。
3. `R = F − C`；再做：
   - **死区：** `|R| < 0.6 网格单元` → 0（去掉块匹配的量化噪声）；
   - **置信度门限：** `conf < τ` → 0；
   - **限幅：** `|R| ≤ 0.25 NDC`（超过多半是误匹配，宁可不补）；
   - **孤立点去除：** 3×3 邻域内非零少于 2 个 → 0。
4. 量化为 `int8`（步长 `1/256 NDC`，范围 ±0.5 NDC），x、y 两个平面，按 `[eye][plane][row]` 排列。
5. 压缩：raw deflate level 1（已有 `ZLIB::ZLIB`）。静止场景几乎全是 0，预计 < 1 KB/帧；大量运动时估计 5–20 KB/帧（未实测）。

每眼 516×541 个点，CPU 计算放在 `residual_flow` 的工作线程里（4b.1 已有，用于统计和 dump），不占 compositor 线程。量级约 56 万点/帧，需要实测；必要时按 2×2 块合并后再算。

### 3.4 帧配对与失效

残差描述的是**客户端看到的上一帧 → 当前帧**，所以：

- 服务端只用**实际发出的帧**更新 `prev`（`encode_request >= 0` 时丢掉的帧不算）。
- 包头带 `prev_frame_idx`。客户端只有在 `prev_frame_idx == history.frame_index` 时才使用残差，否则当作没有。
- 以下情况服务端标记 `discontinuity`，客户端丢弃残差：图层数或类型变化、`fps_divider` 变化、深度源切换、位姿跳变（沿用客户端 11 个 `FRAME_SKIP_BIT` 触发条件里的阈值）、亮度场景切换（全局 SAD 超阈值）。
- 只在 `fps_divider > 1` 且客户端已协商该功能时计算（与 `depth_wanted` 条件一致）。

### 3.5 没有深度时

WayVR 这类应用不提交深度，客户端用恒定深度（`spacewarp_const_depth_m`，默认 2 m）。第一版**这种情况不发残差**。

第二版可以让服务端用包头里声明的恒定深度去算 C，客户端在残差有效时改用这个值。这样残差还能顺带修正“恒定深度不对导致的静止物体视差误差”，见 §10。

---

## 4. 协议

新增 packet variant `to_headset::spacewarp_flow_shard`，结构仿照 `spacewarp_data_shard`（独立 variant，不改现有深度包）：

```cpp
class spacewarp_flow_shard
{
public:
	inline static constexpr size_t max_payload_size = 1360;
	inline static constexpr uint16_t max_shards = 64;  // ~87 KB 上限

	uint64_t frame_idx;       // 与 video_stream_data_shard::frame_idx 相同
	uint16_t shard_idx;
	uint16_t total_shards;

	struct header_t           // 仅 shard 0
	{
		uint64_t prev_frame_idx;   // 残差相对的上一帧
		uint16_t width;            // 每眼网格宽，0 = 仅 discontinuity
		uint16_t height;
		float    ndc_step;         // int8 量化步长（NDC），默认 1/256
		uint32_t uncompressed_size;
		uint8_t  compression;      // 0 = none, 1 = raw deflate
		uint8_t  flags;            // bit0 discontinuity, bit1 has_confidence(保留)
	};
	std::optional<header_t> header;
	std::span<uint8_t> payload;
	data_holder data;
};
```

- **分辨率问题（4b.2 待定）：** 全分辨率残差每帧 `2 眼 × 516×541 × 2 B ≈ 1.1 MB`（未压缩）。静止区域为 0，deflate 后应该很小，但大面积运动时可能远超 `max_shards × max_payload_size ≈ 87 KB`。备选：按 16×16 tile 只发非零 tile；或者发送 2×2 块合并后的 258×270 版本，客户端按深度引导上采样回去。
- 走与深度分片相同的不可靠 UDP 通道和 AES 加密；分片和重组复用 `server/driver/spacewarp_sharding.h` 与客户端 `spacewarp_depth_receiver` 的逻辑（抽出模板或复制精简版）。
- 新增 variant 会改变 `wivrn::protocol_version`。服务端、dashboard、APK 都在本仓库里，一起重新编译即可。
- 能力协商：客户端在 `headset_info` 里声明支持；服务端配置 `spacewarp.residual-flow.enabled`（默认 `false`）。

---

## 5. 客户端

1. **接收：** `spacewarp_flow_receiver`（照 `spacewarp_depth_receiver` 精简）。非阻塞 `lookup(frame_idx)`，解压到 `R8G8_SNORM` 2 层纹理（网格尺寸见 §4 分辨率问题），由 MV pass 读取。
2. **配对：** 与深度相同，在 `stream.cpp` 选深度的地方同时查残差；`prev_frame_idx` 不匹配、超时或 discontinuity 时不绑定，shader 里残差为 0。
3. **Shader：** `spacewarp_depth.frag.glsl` 增加 binding 1 `sampler2DArray residual`（双线性）和 push constant 中的 `residual_scale`（= `ndc_step × 127`，0 = 关闭）：
   ```glsl
   vec2 r = texture(residual, vec3(inUV, view_index)).xy * residual_scale;
   outMotionVector = vec4((cur_ndc - prev_ndc + vec3(r, 0.0)) * pc.mv_scale.xyz, 0.0);
   ```
   深度（`gl_FragDepth`）不变。z 分量不补（物体前后运动由深度变化体现，第一版忽略）。
4. **实时开关：** `debug.wivrn.spacewarp_residual`（默认 1，服务端未启用时没有数据，等于关）；`debug.wivrn.spacewarp_residual_scale`（默认 1.0，调试用）。
5. **统计：** 在现有 `SpaceWarp depth:` 日志行旁增加 `SpaceWarp flow: used= missing= mismatch= disc= avg_decode_us= nonzero%=`。

push constant 已满 128 B（`min_depth_bits` 占了最后一个 `reserved`），`residual_scale` 要么把 push constant 扩到 144 B（Vulkan 只保证 128 B，需先查 Quest 3 的 `maxPushConstantsSize`），要么把 `view_index/depth_mode/flags` 打包成一个 `uint` 腾出 4 B。后者不依赖设备限制，优先考虑。

---

## 6. 性能与带宽预算

| 项目 | 估算 / 实测 |
|---|---|
| 亮度提取（2×4128×4324 → 2× R8） | 离线测试 0.1–1.0 ms（GPU 空闲降频时波动很大，偏悲观）；理论带宽下限 ~0.2 ms。**直接加在编码前的路径上**，要在 VR 负载下用服务端统计日志实测 |
| FFX 金字塔 + SCD + 7 层搜索 + 回读 | 离线测试 2.5–3.9 ms（同上，偏悲观）；异步，不阻塞编码，但占 GPU 时间 |
| CPU 残差 + 压缩 | 待 4b.2 实测 |
| 带宽 | 见 §4 分辨率问题 |
| 客户端 | 解压 + 一次纹理采样 |
| 延迟 | 残差与深度同时就绪，不增加显示延迟；缺失时客户端退回阶段 3 行为 |

如果亮度提取在 VR 负载下超过 0.2 ms，可以用 `WIVRN_FLOW_SCALE=2`（半分辨率亮度，光流每眼 258×270）对比，或者把亮度提取挪到 foveation 之后、延长对应用 swapchain 图像的持有时间。

## 7. 实施分期

| 阶段 | 内容 | 验收 |
|---|---|---|
| 4b.1 | 服务端亮度提取 + FFX 光流 + 回读 + 调试输出（`WIVRN_FLOW_DUMP` 写 `.npy`，`tools/flow_dump_view.py` 出图），不发送 | 离线测试 `test_residual_flow` 通过（**已完成**，§11）；VRChat 中挥手时 dump 出的光流方向正确；VR 负载下的 GPU 时间符合 §6 |
| 4b.2 | CPU 残差 + 协议 + 客户端叠加，默认关 | `test_spacewarp_flow`（编解码、分片、配对）通过；静止场景 `nonzero% < 2%`；开关 A/B 时静止场景无退化 |
| 4b.3 | 调参：死区、置信度、限幅、分辨率；客户端按深度引导的上采样（joint bilateral，消除边缘处残差外溢） | 挥手、拖动 WayVR 窗口、看别人 avatar 时重影明显减轻；记录 `nonzero%`、字节数、GPU 时间 |
| 4b.4（可选） | 手柄、射线用追踪位姿直接算 MV（需要从 DXVK 拿到对应像素的掩码，或者用光流置信度区域近似）；§3.5 的无深度残差 | 射线重影减轻 |

---

## 8. 验证

### 8.1 离线

- **合成平移：** 对一张纹理图做已知的 `(dx, dy)` 平移（含亚像素），光流误差 < 0.3 网格单元。
- **相机运动抵消：** 用已知深度图 + 位姿变换渲染两帧（`tests/` 里用 CPU 光栅化即可），残差 R 在静止场景中 ≥ 98% 为 0。
- **局部运动：** 背景静止、一个方块移动，残差只出现在方块区域，方向和大小正确；遮挡边缘的置信度低。
- **量化与压缩往返：** int8 + deflate 无损往返；全零帧 < 100 B。

### 8.2 真机（Quest 3 + VRChat）

前提：半帧开启，真实深度正常（`via=pre_clear`、`real≈451/10 s`）。

| 场景 | 动作 | 对比 | 期望 |
|---|---|---|---|
| 静止墙角、桌子 | 只平移头部 | 残差开 / 关 | 开启后**不变差**（残差应 ≈ 0） |
| 自己的手 | 头不动，挥手 | 开 / 关 | 开启后重影明显减轻 |
| 镜子里或别人的 avatar | 头不动 | 开 / 关 | 同上 |
| WayVR 窗口（4b.4 后） | 拖动窗口 | 开 / 关 | 同上 |
| 快速转头 + 平移 | 混合 | 开 / 关 | 不出现撕裂和大块错位（检验限幅、置信度门限） |

同时记录：服务端 GPU 时间（P0 及异步部分）、每帧残差字节数、客户端 `SpaceWarp flow:` 统计、VrApi 的 `ASW=`、`Stale=`。

---

## 9. 风险与对策

| 风险 | 表现 | 对策 |
|---|---|---|
| 误匹配 | 局部被拖着走、闪烁 | 双向一致性置信度、死区、限幅、孤立点去除；默认关；实时开关 |
| 遮挡区域 | 物体移开后露出的背景没有正确的来源 | 残差在低置信度处为 0，退回相机 MV（与现在相同） |
| 细长、快速物体（手柄射线） | 光流跟不住 | 4b.4 用追踪位姿单独处理 |
| 半透明、粒子、UI | 运动方向含糊 | 置信度门限；接受局限 |
| 8×8 块在物体边缘外溢 | 物体周围的背景被拖动 | 4b.3 深度引导上采样；残差只在深度相近的区域扩散（受 384² 深度分辨率限制，可能需要提高深度分辨率） |
| 亮度提取拖慢编码 | 端到端延迟增加 | 服务端统计日志 / Perfetto 测量，超标则改方案（§6） |
| 快路径图像生命周期 | 读到应用已重写的图像 | 亮度提取必须在主 cmd 内，与 foveation 同一次提交 |
| FFX 光流占 GPU | 全分辨率每帧数 ms GPU 时间，与 VRChat 渲染争抢 | 实测；`WIVRN_FLOW_SCALE=2` 降到 1/4 |
| 协议版本变化 | 旧 APK 连不上 | 本来就要求三端同源编译 |

---

## 10. 待定问题

1. ~~网格分辨率~~：`2026-12-20` 定为全分辨率 FFX（8×8 块，每眼 516×541）。发送分辨率见 §4。
2. ~~亮度提取分辨率~~：全分辨率；`WIVRN_FLOW_SCALE` 留作对比开关。
3. 无深度应用（WayVR）是否值得在 4b.2 就支持恒定深度残差（§3.5），这样拖动窗口的问题能更早改善。
4. 是否需要 z 分量（物体前后运动）。目前判断 ASW 对 z 不敏感，第一版忽略。
5. 双向匹配让异步部分的成本翻倍；FFX 不输出置信度，先看局部搜索回退 + 中值滤波是否够用。
6. 客户端 MV swapchain 只有 `420×440`，比光流网格还粗；残差在客户端是否需要更高分辨率的 MV（取决于 Quest 运行时接受的 MV 尺寸）。

---

## 11. 4b.1 实现记录（`2026-12-20`）

**文件：**
- `server/compositor/residual_flow.{h,cpp}`：资源、描述符集（按 parity × 眼预先建好，92 个）、调度、回读、工作线程（统计日志、dump）。
- `server/compositor/shaders/flow_luma.comp`：亮度提取。
- `server/compositor/shaders/ffx/`：FFX 着色器（见其 `README.md`）。
- `cmake/CompileGLSL.cmake`：`.hlsl` 分支。
- `server/compositor/compositor.{h,cpp}`：`layer_commit()` 中 `foveate()` 之前录亮度，编码器启动后 `submit()`。
- `tests/test_residual_flow.cpp`（`-DWIVRN_BUILD_TEST=ON` 时构建 `test_residual_flow`）。
- `tools/flow_dump_view.py`：dump 出图（当前/上一帧亮度、方向色轮、运动箭头、补偿前后差值）。

**开关（环境变量，服务端）：**

| 变量 | 含义 |
|---|---|
| `WIVRN_RESIDUAL_FLOW` | 0（默认）关；1 仅 `fps_divider > 1` 时；2 始终 |
| `WIVRN_FLOW_SCALE` | 亮度下采样倍数，默认 1（全分辨率） |
| `WIVRN_FLOW_DUMP` | dump 目录；每次 dump 写 `flow_<帧>_prev_<帧>.npy`（int16 `[眼][h][w][2]`）和 `luma_*.npy`（mip 2，`[当前/上一帧][眼][h][w]`） |
| `WIVRN_FLOW_DUMP_INTERVAL` / `_COUNT` | 每隔多少帧 dump 一次（默认 90）/ 最多几次（默认 20） |

每 2 秒一行日志：`residual_flow: frames= gaps= scd= gpu luma= flow= (max) nonzero= mean|v|= max|v|=`。

**离线测试结果（RX 7900 XTX，1000×1080 每眼）：**
- 左眼整体平移 (+5, −3)：光流 (−5, +3)，100% 的块精确。
- 右眼背景静止、256² 方块移动 (+12, +7)：方块内 (−12, −7) 100% 精确，背景 100% 为 0。
- 前 6 帧为 0（FFX 重置后的场景切换预热），符合预期。
- 运动补偿后的平均差值：左眼 6.07 → 1.69，右眼 0.91 → 0.15。
- 全分辨率 4128×4324 时：亮度 0.7–1.3 ms，光流 2.5–3.9 ms（测试中 GPU 空闲降频，偏悲观，待 VR 负载下实测）。

**VR 实测（`2026-12-20`，Quest 3 + VRChat，半帧 46 fps）：** 光流几乎不跳帧（`gaps=0`）；亮度约 0.26 ms（编码前路径），光流约 7 ms（GPU 时间戳跨度，与 VRChat 共享 GPU）。转头时补偿后差值 13.3 → 1.1，方向正确。几乎静止的画面里，网格地板的细线会出现沿线方向、最大约 20 px 的伪运动（孔径问题），4b.2 用结构张量投影处理（§12）。用户判断：需要半帧时 VRChat 多半卡在 CPU，GPU 有余量，光流的 GPU 开销可以接受。

---

## 12. 4b.2 实现记录（`2026-12-20`）

**数据流：**

```
layer_commit(N): 录亮度（带 view_info.pose/fov[N]） ──► residual_flow::submit ──► GPU：金字塔 → 结构张量 → SCD → 7 层搜索 → 回读
depth_capture 发送线程：编码深度 N ──► compositor::wrap_depth_sink ──► flow_sender::on_depth（复制未压缩的码值）──► 原 sink（发给头显）
residual_flow 工作线程：结果 N ──► flow_sender::on_result：
    预热/场景切换 → 不发
    等深度 N（最多 20 ms）→ compute_flow_residual → deflate → 超预算不发 → wivrn_session::send_spacewarp_flow → spacewarp_flow_shard
头显：spacewarp_flow_receiver（网络线程重组，工作线程解压）──► stream.cpp 按 frame_idx 查找 ──► stream_spacewarp::record：
    prev_frame_idx == history.frame_index 才用 ──► R8G8_SNORM 2 层纹理 ──► spacewarp_depth.frag.glsl：mv.xy += 双线性残差
```

**与 §3–§5 的差异：**
- **孔径问题（细线、边缘）：** 新 pass `shaders/flow_structure.comp`，在当前帧亮度 mip 1 上按块（16×16 窗口）算结构张量，输出 2×2 投影矩阵 P：纹理/角点 P = I，边缘只保留法向分量 P = n nᵀ，平坦区域 P = 0。CPU 上残差先乘 P 再做死区。阈值：`WIVRN_FLOW_FLAT`（默认 4，平均梯度平方，亮度单位²）、`WIVRN_FLOW_EDGE_LOW/HIGH`（λmin/λmax，默认 0.05 / 0.25）。没有用双向一致性（成本翻倍），先看投影的效果。
- **量化：** 单位是亮度像素而不是固定 NDC：`WIVRN_FLOW_STEP_PX`（默认 2 px），int8 范围 ±127 步 = ±254 px，超出的格子丢弃（多半是误匹配）。包头带每轴的 `ndc_step`。
- **布局：** `int8 [眼][行][列][x, y]`（交错，不是分平面），头显直接 memcpy 到 R8G8_SNORM 暂存缓冲。
- **包头：** 增加 `luma_width/height`；头显纹理坐标 `tc = uv × luma / (8 × grid)`，因为 grid × 8 一般比亮度尺寸大（4324 → 541 × 8 = 4328）。
- **空残差不发：** 全部为 0 时不发包，头显把“缺失”当作没有残差，结果相同。
- **push constant：** `view_index / depth_mode / flags` 打包进一个 `uint`，腾出 `residual_scale`（`packHalf2x16(ndc_step × 127)`）和 `luma_size`，仍是 128 B。`spacewarp.glsl` 同步改了布局。
- **能力协商：** 没有单独协商。新 packet variant 改了协议版本，服务端和 APK 必须一起更新；服务端只在有深度流（头显声明了 XR_FB_space_warp）时才有残差可发。默认关：服务端不设 `WIVRN_RESIDUAL_FLOW` 就不计算。

**相机光流：** `server/compositor/flow_residual.cpp` 的 `camera_transform` 与头显的 `prev_clip_from_cur_view`（单位 app space delta）、`spacewarp_projection_matrix()` 和 `spacewarp_depth.frag.glsl` 的深度解码/钳位（`out_near = clamp(near, 0.05, 10)`、`min_depth = 0.1 m`）一致。深度用发给头显的同一份码值（`encoded_depth_frame::codes`），按块中心最近邻取样。

**文件：**
- `common/spacewarp_flow_codec.{h,cpp}`：int8 残差的 raw deflate 编解码；默认 `delta_deflate`（x、y 分量各自沿数据流做差分再 deflate）。
- `common/wivrn_packets.h`：`to_headset::spacewarp_flow_shard`（`max_shards = 128`）。
- `server/compositor/flow_residual.{h,cpp}`：深度缓存、相机光流、残差、投影、死区、孤立点去除、量化（不依赖 Vulkan）。
- `server/compositor/flow_sender.{h,cpp}`：配对、预算、统计、dump。
- `server/compositor/shaders/flow_structure.comp`；`residual_flow` 增加 pose/fov、投影回读、回调移出锁外。
- `server/driver/spacewarp_sharding.h`：`encoded_flow_frame`、`spacewarp_emit_flow_shards`；`wivrn_session::send_spacewarp_flow`。
- `client/scenes/spacewarp_flow_receiver.{h,cpp}`；`stream.{h,cpp}`、`stream_spacewarp.{h,cpp}`、`shaders/spacewarp_depth.frag.glsl`、`shaders/spacewarp.glsl`。
- `tests/test_flow_residual.cpp`（CPU，命令见文件头）；`tests/test_residual_flow.cpp` 增加残差端到端检查。

**开关：**

| 变量 / 属性 | 位置 | 含义 |
|---|---|---|
| `WIVRN_RESIDUAL_FLOW` | 服务端 | 同 4b.1；开了才会发残差 |
| `WIVRN_FLOW_SEND` | 服务端 | 默认 1；0 = 只计算和统计，不发 |
| `WIVRN_FLOW_DEAD_ZONE_PX` | 服务端 | 默认 1.5 |
| `WIVRN_FLOW_STEP_PX` | 服务端 | 默认 2 |
| `WIVRN_FLOW_MIN_NEIGHBOURS` | 服务端 | 默认 2（8 邻域） |
| `WIVRN_FLOW_MIN_DEPTH_M` | 服务端 | 默认 0.1，须与头显 `spacewarp_min_depth_m` 一致 |
| `WIVRN_FLOW_MAX_KB` | 服务端 | 每帧压缩后上限，默认 160 KB（协议上限约 170 KB：128 分片 × 1360 B）。超了先把量化步长翻倍重编，最多 3 次，仍超才整帧不发 |
| `WIVRN_FLOW_OVERLAY_MASK` | 服务端 | 默认 1：quad/cylinder 图层（WayVR 面板等）覆盖的格子不发残差。真机上残差会把面板扭曲，关掉残差面板就正常 |
| `WIVRN_FLOW_OVERLAY_MARGIN` | 服务端 | 面板遮罩向外扩的格子数，默认 1 |
| `WIVRN_FLOW_VERIFY` | 服务端 | 残差用图像验证，默认 1。每帧回读 mip 2 亮度（约 4.5 MB），对每个残差比较"仅相机运动"和"相机运动+残差"两种位移下 3×3 窗口的 SAD，不够好就丢弃。按残差从大到小验证，每眼最多 20000 格，其余短于 3 px 的丢弃。另外超过 20 px 的残差需要 8 邻域里至少 3 个方向一致，否则当作跟丢丢弃 |
| `WIVRN_FLOW_VERIFY_RATIO` / `WIVRN_FLOW_VERIFY_GAIN` | 服务端 | 验证阈值，默认 0.85 / 1：残差后 SAD 要低于相机 SAD 的 0.85 倍，且每像素至少低 1 个灰度。2026-12-20 离线回放 57 帧（墙上文字板）：对齐误差 仅相机 10.01 → 未验证残差 6.02 → 验证后 5.64；静止帧里未验证残差会把误差从约 3.4 拉到约 9，验证后回到约 3.5。CPU 3.2 → 4.9 ms/帧 |
| `WIVRN_FLOW_FLAT`、`WIVRN_FLOW_EDGE_LOW/HIGH` | 服务端 | 结构张量阈值 |
| `debug.wivrn.spacewarp_residual` | 头显 | 默认 1；0 = 不叠加残差（A/B 对比） |
| `debug.wivrn.spacewarp_residual_scale` | 头显 | 默认 1.0，残差倍数（调试） |

日志：服务端每 2 秒 `flow_residual: results= sent= empty= over_budget= warmup= scd= no_depth= | nonzero= mean|r|= bytes avg= max= cpu=`；头显每 10 秒 `SpaceWarp flow: used= missing= mismatch= off= | rx ...`。dump 时额外写 `residual_*.npy`（int8 `[眼][h][w][2]`，单位 step）和 `proj_*.npy`，`tools/flow_dump_view.py` 画在第 4 行。

**离线测试：**
- `test_flow_residual`（CPU）：相机光流与头显 glm 代码逐点一致（最大误差 6.7e-16 NDC）；只有相机运动时 558,312 个格子残差全为 0；运动物体 3600/3600 格正确、物体外 0；边缘投影只留法向分量；孤立点去除；deflate 往返、截断检测；分片 + 序列化往返；深度缓存等待逻辑。全分辨率残差 CPU 2.3 ms，deflate 0.3 ms（480×480 px 运动物体压到 11 KB）。
- `test_residual_flow`（GPU）：静止相机、恒定深度时，满秩格子的残差 100% 等于内容运动，方块 93–96%，背景 0%。合成纹理较平滑，只有约 30% 的格子判为满秩，其余按边缘/平坦处理。

**待真机验证：** 静止场景 `nonzero% < 2%`（主要看网格线伪运动是否被投影消掉）；挥手、拖动 WayVR 窗口时 `bytes` 与预算；`debug.wivrn.spacewarp_residual` 0/1 A/B 对比重影。
