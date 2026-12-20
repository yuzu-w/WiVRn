# WiVRn 外置眼追注视点编码（External Gaze Foveation）项目计划

> 本文件供 Claude Code 使用。代码事实基于 WiVRn master `58c0e01`（2026-09-15）。
> 开工前请在实际检出的版本上重新确认文中提到的文件、函数和行为，若不一致以代码为准，并更新本文件。

## 1. 目标

让没有内置眼追的 Quest 3，使用外置眼追设备（闭源软件，可输出多路 VRCFT 格式 OSC）的视线数据，驱动 WiVRn 已有的注视点编码（foveated encoding），使高清区域跟随视线移动，而不是固定在画面中心。

### 非目标

- 不修改 Quest 端客户端，不修改 `wivrn_packets.h` 中的网络协议。
- 不向 OpenXR 应用暴露视线（不做 `XR_EXT_eye_gaze_interaction`）。VRChat 仍经原有 OSC 通路获取眼追。
- 不做渲染层面的注视点渲染，只影响串流编码。
- 服务端不包含任何 OSC / VRChat 相关代码（维护者明确不接受游戏相关代码进入 WiVRn，保持可合并上游的可能性）。

## 2. 已确认的代码事实

| 事实 | 位置 |
|---|---|
| 注视点重采样在应用帧提交之后、编码之前执行：合成器调用 `foveation.foveate(...)` 后交给 encoder | `server/compositor/compositor.cpp` |
| `foveation` 类持有 `xrt_quat gaze`，受 `std::mutex mutex` 保护；`update_ubo()` 只在视线等参数变化时调用 `compute_params()` 重算 | `server/compositor/foveation.h/.cpp` |
| 视线由 `foveation::update_tracking()` 从头显 tracking 包中的 `device_id::EYE_GAZE` 写入；Quest 3 不上报该设备，所以这里不会覆盖外部写入 | `server/compositor/foveation.cpp` |
| 头显端的视线姿态是**相对 view（头部）空间**定位的 | `client/scenes/stream_tracking.cpp` |
| 视线为全零四元数时视为无视线：回退到画面中心，并加入约 10° 的自然视线向下偏移 | `foveation::compute_params()` |
| WiVRn 只用**一个合成视线**，结合会聚距离（默认 1 m）为左右眼分别推算水平中心 | `convergence_angle()` / `compute_params()` |
| `yaw_pitch(quat)` 是文件内 static 函数，定义了四元数到角度的约定 | `server/compositor/foveation.cpp` |
| 客户端设置里的 "Foveation center override" 会覆盖视线；测试时必须关闭 | `update_foveation_center_override()` |
| 服务端配置为 JSON，结构体定义在 `server/driver/configuration.h`，解析在 `configuration.cpp`（nlohmann::json） | `server/driver/` |

## 3. 架构

```
外置眼追软件 (闭源)
  ├── OSC → VRChat (原样保留, 例如 :9000)
  └── OSC → gaze-bridge (新, 例如 127.0.0.1:9020)
                │  解析 OSC、校准映射、平滑、眨眼/超时判断
                ▼
          UDP 通用视线协议 (127.0.0.1:9021)
                ▼
WiVRn server: external_gaze 接收线程
                │  写入 foveation::gaze (加锁)
                ▼
compositor → foveate() → encoder → Quest 3
```

两部分解耦：
- **WiVRn 服务端补丁**：只认一个与来源无关的小协议，体积小、便于审阅、可尝试提交上游。
- **gaze-bridge**：独立程序，负责一切设备相关、OSC 相关、校准相关的逻辑，可以快速迭代。

### 3.1 通用视线协议（v1，草案）

单个 UDP 包，小端序，固定长度 32 字节：

| 偏移 | 类型 | 字段 | 说明 |
|---|---|---|---|
| 0 | `u32` | magic | `0x5A475657`（"WVGZ"） |
| 4 | `u16` | version | `1` |
| 6 | `u16` | flags | bit0 = valid（0 表示无视线/眨眼/丢失，服务端写零四元数） |
| 8 | `i64` | timestamp_ns | 发送端 `CLOCK_MONOTONIC`，同机器可直接与服务端比较 |
| 16 | `f32` ×4 | quat x, y, z, w | 头部空间下的合成视线方向 |

- 服务端只绑定 loopback，丢弃 magic / version / 长度不符的包。
- 设计时保留扩展余地（例如 v2 加左右眼独立视线或置信度），但 v1 不实现。

## 4. 分阶段计划

每个阶段结束都要能独立验证，完成后提交一次。

### 阶段 0：环境与基线

1. 在 CachyOS 上从源码构建 WiVRn server（构建依赖和命令从仓库 README / CMake 中确认，不要猜）。
2. **版本匹配**：头显上装的是商店版客户端，服务端和客户端协议版本不匹配会拒绝连接。选择与头显客户端版本对应的 release tag 作为开发基线，在其上建分支；若必须用 master，需同时侧载对应客户端。
3. 确认未改动的自编译服务端可以正常连接 Quest 3、跑 VRChat（经 xrizer），并记录基线：统计中的编码、解码、总延迟，以及启用注视点编码时的画面表现。

**验收**：自编译版本与原安装版本行为一致。

### 阶段 1：OSC 抓包与约定确认

1. 写一个 Python 抓包脚本（`python-osc`），监听 `127.0.0.1:9020`，打印所有含 `eye` / `Eye` 的地址与参数、以及接收频率。
2. 确认眼追软件实际输出的是哪种格式：
   - VRChat 原生：`/tracking/eye/LeftRightPitchYaw`、`/tracking/eye/EyesClosedAmount` 等（角度）；
   - VRCFT Unified Expressions：`/avatar/parameters/v2/EyeLeftX`、`v2/EyeLeftY`、`v2/EyeLidLeft` 等（-1..1 归一化）。
3. 依次看左、右、上、下和正前方，记录各参数的数值和符号。
4. 观察视线静止时是否持续发包（决定超时阈值）、发包频率大约多少。

**验收**：在本文件第 6 节填写实测结果。

### 阶段 2：服务端 external gaze 输入

1. 配置项（名称可调整，保持与现有风格一致）：
   ```json
   "external-gaze": { "enabled": true, "port": 9021, "timeout-ms": 200 }
   ```
   在 `configuration.h/.cpp` 中加入字段与解析，默认关闭。
2. 在 `foveation` 中新增公开方法，例如 `set_external_gaze(const xrt_quat &)`，加锁写入 `gaze`。
3. 新增 `external_gaze_receiver`（独立线程）：
   - 绑定 `127.0.0.1:port`，按 3.1 协议解析；
   - valid 时写入四元数，invalid 时写零四元数；
   - 超过 `timeout-ms` 没有新包时写零四元数（只写一次，避免每帧加锁）；
   - 析构时干净退出线程。
4. 生命周期挂在 compositor 或 session 上（在代码中确认 `foveation` 的持有者和可达路径），会话结束时停止。
5. 新增调试日志（debug 级别）：收到包的频率、最近一次时间戳与服务端当前时间的差值。
6. 为四元数约定写一个小测试或调试断言：构造已知 yaw/pitch 的四元数，经 `yaw_pitch()` 转回，确认数值与符号一致（可能需要把 `yaw_pitch` 暴露到头文件或测试中）。
7. 写一个极简测试发送器（Python），发送固定角度或慢速画圈的视线，用于脱离眼追设备单独验证。

**验收**：
- 关闭配置时行为与基线完全一致。
- 用测试发送器画圈时，头显内高清区域跟随移动；停止发送后在超时时间内回到默认中心。
- 左右、上下方向与预期一致。

### 阶段 3：gaze-bridge

独立程序，先用 Python 实现（UDP 转发的额外延迟可忽略），放在仓库外或 `tools/` 下，视是否计划上游而定。

1. 输入：监听 OSC，支持阶段 1 确认的格式（至少实现实测那一种，结构上允许添加另一种）。
2. 映射：
   - 原生角度格式：左右眼 pitch/yaw 取平均得到合成视线；
   - 归一化格式：`angle = value * scale + offset`，scale/offset 来自校准配置。
3. 构造头部空间四元数（约定与阶段 2 第 6 步测试一致）。
4. 眨眼与丢失：眼睑闭合超过阈值时发送 invalid，或冻结上一次视线（两种策略做成可配置，实测选择）。
5. 平滑：可选的轻度指数平滑，默认很弱；扫视（角速度超过阈值）时跳过平滑，避免拖尾。
6. 配置文件（TOML 或 JSON）：OSC 端口、目标端口、格式、校准参数、平滑与眨眼参数。
7. 运行时统计输出：输入频率、输出频率、当前角度。

**验收**：接真实眼追设备，高清区跟随视线；眨眼时不乱跳；VRChat 中眼追仍正常工作。

### 阶段 4：校准与主观验证

1. 可视化难点：注视点效果在默认强度下不易察觉。临时加一个仅开发用的开关（环境变量即可）把注视点编码强度调到很高，让低清区域明显，便于肉眼判断中心位置。
2. 校准流程（bridge 侧）：在头显中注视若干已知方向的点（正前方、左右上下各约 15–20°），记录原始值，拟合 scale/offset，写回配置。可以先手工完成，稳定后再做成交互式命令。
3. 在 VRChat 常见场景中测试：阅读远处文字、快速扫视、转头同时注视固定物体（前庭眼反射时眼球反向转动）。

**验收**：在正常强度下，注视的物体稳定处于清晰区域；记录仍能察觉的问题。

### 阶段 5：延迟与参数调优

1. 利用阶段 2 的日志估算"bridge 发送 → 服务端使用"的延迟；结合 WiVRn 统计中的编码、解码耗时，得到 `foveate() → 显示` 这一段。
2. 在同样画质下比较：固定注视点 vs 外置眼追注视点，可降低的注视点尺寸与码率；重点观察 Quest 3 解码耗时是否下降。
3. 根据眼追精度和延迟，确定推荐的注视点强度与会聚距离设置，写入 README。
4. 若感觉高清区跟不上，先检查编码/解码耗时，再怀疑视线数据。

### 阶段 6（可选）：整理为可上游提交的形态

1. 服务端补丁只包含：配置项、通用 UDP 视线输入、文档；不含 OSC。
2. 补充文档：协议说明、配置示例、安全说明（仅 loopback）。
3. 考虑与维护者先在 issue 中讨论接口设计再提交 PR。

## 5. 风险与应对

| 风险 | 应对 |
|---|---|
| 服务端与商店版客户端版本不匹配 | 阶段 0 选定匹配的 release tag 作为基线 |
| 四元数/角度正负号约定搞反 | 阶段 2 的往返测试 + 测试发送器先验证，再接真实设备 |
| 外置眼追精度不足、佩戴移动后漂移 | 注视点强度保守；校准流程可快速重做 |
| OSC 仅在数值变化时发包，静止时被误判超时 | 阶段 1 实测后设定超时；bridge 端可按固定频率重发最后值 |
| 眼追软件内部延迟未知且不可控 | 只能靠加大高清区折中；阶段 5 量化 |
| 上游代码结构变动（该区域近期重构较多） | 补丁保持小而集中，定期 rebase |
| 客户端开启了 Foveation center override | 测试清单中明确要求关闭 |

## 6. 实测结果（2026-09-16）

- 头显客户端 / 服务端基线：两端都是本地构建（服务端 makepkg 自 `main`，客户端 `org.meumeu.wivrn.local`），无版本匹配问题，基线即当前 `main`。
- 眼追软件 OSC 格式：VRCFT 旧版参数名，前缀可配置，当前为 `/papertracker`。
- 使用的地址：`/papertracker/EyesX`、`/papertracker/EyesY`、`/papertracker/LeftEyeLid`、`/papertracker/RightEyeLid`。
- 符号：`EyesX` 右看为正，`EyesY` 上看为正（软件文档说明，待 gaze-calib 在头显中确认）。观察到的范围约 -0.63…+0.17（X）、-0.48…+0.01（Y），量程待校准。
- 发包频率：4 个地址各约 60 Hz，静止时持续发包，可用 200 ms 超时。
- 眼睑：0…1，1 = 睁眼，眨眼时降到约 0。

### 6.2 进度（2026-09-16）

- gaze-calib 在头显中验证通过：方向符号正确，13 点校准 + 离群剔除 + 留一法选模型，中心误差约 1°。左 30° 处眼追丢失（`far left` 被剔除）。
- WiVRn 侧接口已提交（commit 9f4987fb）：`external-gaze` 配置项、`external_gaze_receiver` 线程（`server/driver/external_gaze.cpp`）、`foveation::set_external_gaze()`、`docs/configuration.md` 协议说明。
- gaze-bridge 守护进程完成，本机验证 120 Hz 输出。
- 阶段 2 验收通过（2026-09-16 晚）：合成视线左右、上下方向正确，画圈跟随连续，停止后回到默认中心；接真实眼追正常。
- gaze-calib 改为 `XR_EXTX_overlay` 叠加层会话（WiVRn 运行时已支持），可在游戏运行时校准；gaze-bridge 把原始 OSC 镜像到 9101 供 calib 使用，并在配置文件变化后自动重载校准。
- 待做：阶段 4/5 的主观与延迟调优。

### 6.3 进度（2026-10-26）

- 全部功能合并为单个 Qt GUI 程序 `wivrn-gaze`，日志分级，校准点位直接读 PaperTracker 的 `config.ini`。
- 映射默认改为解析式反推 PaperTracker 自身的校准，不需要在这边再校准一次。
- 几何修正：`overlayYOffsetPx` 是 1024 px 纹理上的像素偏移，折算成米要乘 `calibrationOverlayWidthMeters / 1023`，之前写死 3.2 m（测量时的叠加层宽度），在 6 m 设置下只有应有值的一半。
- 新增头显内校验：叠加层可同时显示九个目标点，GUI 实时显示注视点离最近目标的角度差；以及手动微调（每轴 gain + offset），标记距离默认从 1.5 m 改为 6 m（近处标记两眼视差约 1.2°，看起来会重影和偏移）。
- 新增 PaperTracker 自身校准质量评估：`config.ini` 里存有每个目标点记录的瞳孔位置，拟合回目标布局得到的残差就是整条链路精度的下限。当前这台头显为 7.5° rms，最差 `up` 15.8°（该样本眼睑只睁开一半，瞳孔被遮挡）——叠加层设为 6 m 宽时外侧目标在 ±40°，超出眼球舒适转动范围。建议把 `calibrationOverlayWidthMeters` 调小后重新在 PaperTracker 里校准。

### 6.1 架构调整

桥接与校准工具独立为仓库 `~/Android/wivrn-gaze-bridge`（C++20 / CMake，依赖 OpenXR loader、Vulkan、nlohmann-json）。其中 `gaze-calib` 是一个仅用 quad 合成层的 OpenXR 程序，在 VIEW 空间渲染注视点标记并做 9 点仿射校准；`gaze-bridge` 守护进程复用同一核心，按第 3.1 节协议发送给 WiVRn。WiVRn 侧只保留阶段 2 描述的接口。四元数约定已用 `yaw_pitch()` 的移植版做往返自测：yaw > 0 向左，pitch > 0 向上，`EyesX` 映射为负 yaw。

## 7. 给 Claude Code 的工作约定

- 每个阶段开始前先阅读相关源码并复述理解，发现与本文件不一致的地方先指出。
- 不修改 `client/` 与网络协议相关文件。
- 构建命令、依赖和代码风格从仓库现有文件中获取（CMake、`.clang-format` 等），不要臆测。
- 改动保持小而可审阅，每个阶段单独提交，提交信息说明验收结果。
- 需要真机测试的步骤，给出明确的测试步骤和观察要点，由用户执行并反馈。
