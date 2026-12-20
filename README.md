<h1 align="center"> WiVRn </h1>

<div align="center">
  
[![License: GPL v3](images/License-GPLv3-blue.svg)](https://www.gnu.org/licenses/gpl-3.0) ![CI](https://github.com/WiVRn/WiVRn/workflows/Build/badge.svg) ![Format](https://github.com/WiVRn/WiVRn/workflows/Format/badge.svg)
  
</div>
<p align="center"><img src="images/wivrn.svg" width="180"></p>
<h3 align="center">Fully FOSS PCVR streamer</h3>

---

# `spacewarp-experimental` 分支新增特性

本分支基于上游 WiVRn `v26.11`，重点面向 **Quest 3** 加入了 **Application SpaceWarp（`XR_FB_space_warp`）** 实验性实现，并集成 **外部注视点输入** 与 **Quest 3 低延迟 / 扩展刷新率 / 键盘透视** 等改进。

> [!WARNING]
> 本分支扩展了串流协议（`to_headset::spacewarp_data_shard`），与上游 WiVRn **不兼容**。服务端（`wivrn-server`）与头显端 APK 必须从同一提交配对编译安装。

## 1. Application SpaceWarp（`XR_FB_space_warp`）

### 1.1 触发机制与运行策略
- 在头显端设置中选择**非自动刷新率**后，开启 **Application SpaceWarp**（设置项写入 `fps_divider = 2`），应用与编码器以一半刷新率渲染，头显端利用 `XR_FB_space_warp` 合成补帧至目标刷新率。
- 半帧率模式下自动禁用 `late_frame_selection` 与 `late_latch`，避免与 Runtime 补帧节拍冲突；同时默认开启 AppSW GPU Boost（`debug.wivrn.spacewarp_gpu_boost`）。

### 1.2 实现架构

1. **双源真实深度获取（服务端）**
   - **Priority 1 — 原生 OpenXR 深度层**：开启 Monado `XRT_FEATURE_OPENXR_LAYER_DEPTH=ON`，通过 `depth_downsample.comp` 对应用提交的 `XR_KHR_composition_layer_depth` 做 Vulkan 计算着色器降采样；在视频编码器启动后执行，不增加视频编码首帧延迟。
   - **Priority 2 — 外部深度 IPC（`WVD1` v2）**：面向不提交 OpenXR 深度层的应用（如 VRChat），通过无锁 seqlock 环形共享内存（默认 `/dev/shm/wivrn_ext_depth`，192 B `SlotHeader`）+ 本机 UDP ping（默认 `127.0.0.1:9022`）接收外部深度（如补丁版 DXVK）：
     - 借助 Monado `frame_predicted_hook` 广播 `app_display_time_ns`，由生产者回显，实现深度与渲染帧的 1:1 精确配对。
     - 同步接收每眼行主序 `3×4` World-to-View 矩阵（`view_matrix[2][12]`）、`ipd_world`、`pose_flags` 与从投影矩阵 `P` 自动反推的裁剪面，兼容 Reversed-Z 与 Infinite Far。

2. **6DoF 应用相机增量（`app_space_delta_pose`）与角色缩放归一化**
   - 服务端结合 OpenXR 眼位姿 `E` 与外部导出相机矩阵 `V` 计算应用空间帧间运动：
     `delta = E_prev * (V_prev * inv(V_cur))_scaled * inv(E_cur)`
     该形式会在相对乘法中自然抵消 Unity 左手世界到右手视图空间的 `det(R) = -1` 镜像。
   - 按 `scale = ipd_xr / ipd_world` 自动换算游戏世界单位与 VRChat 角色缩放（支持 `0.02× ~ 50×`），并同步缩放平移与编码 `near_z`/`far_z` 至物理米制空间。
   - 内置多层安全门控：斜投影（如平面镜 `oblique_proj`）、非正交/异常行列式矩阵、左右眼增量不一致（旋转偏差 `> 2°` 或平移偏差超限）、手系翻转、缩放突变（`> 5%`）、瞬移/切场景（`> 2.0 m` 或 `> 45°`）以及无位姿帧，都会自动重置基线并下发 `discontinuity` / `FRAME_SKIP`。

3. **深度编码、压缩与分片传输**
   - 默认采用 `d16_log_depth` 对数线性深度编码（`u = log2(z / near_z) / log2(far_z / near_z)`，同时兼顾毫米级近景与千米级远景，亦支持 `d16_unorm_standard`），默认最高 `384×384`/眼、12-bit 量化。
   - 压缩管线为 **MED 2D 预测 + ZigZag + 高低字节平面拆分 + raw deflate（`zlib_med_bs`）**，并保留可选 `lz4_med_bs`。
   - UDP 分片严格限幅 `<= 1412 B`；`shard 0` 附带 `app_delta`、左右手柄 grip/palm 位姿 `hands[2]` 以及按提交顺序排列的 3D overlay 描述（最多 16 个 Quad/Cylinder）。
   - 头显端由独立线程异步重组与解码，主渲染线程按 `frame_idx` 非阻塞查询。

4. **头显端 Multiview 单 Pass 合成与解析运动向量**
   - 使用单个 `GL_EXT_multiview` RenderPass 一次覆盖双眼，配合双缓冲 864 B UBO 与预计算解码常数；无真实深度或触发 `FRAME_SKIP` 时回退 Stage 1 恒定深度固定管线（不写 `gl_FragDepth`，保留 Adreno Early-Z 与 UBWC 压缩）。
   - **纯解析运动向量路线（已移除早期 Stage 4b 像素级光流残差管线）**：彻底避免低纹理/重复图案/高速运动场景下的光流误匹配与画面撕裂。
   - **3D 深度门控手柄运动向量**：服务端只读采集手柄 grip（回退 palm）位姿；着色器先做 2D UV AABB 快速剔除（跳过绝大多数像素），再按手柄本地坐标 3D 椭球做深度门控并用 `smoothstep` 平滑混合刚体手柄运动向量，不污染背景且单手追踪跳变不会触发整帧跳过。
   - **3D OpenXR Overlay 独立绘制（Quad / Cylinder）**：在同一 RenderPass 中按提交顺序绘制 WayVR 等 3D 浮窗的精确硬件深度与仅跟随头部/自身拖拽的运动向量（不受 `app_space_delta_pose` 影响），消除应用摇杆移动或转向时的浮窗重影。

### 1.3 快速配置与文档入口

在 `~/.config/wivrn/config.json` 中启用外部深度接收器（配合外部深度导出器使用）：

```json
{
  "external-depth": {
    "enabled": true,
    "shm-path": "/dev/shm/wivrn_ext_depth",
    "udp-port": 9022
  }
}
```

头显端可通过 `adb shell setprop debug.wivrn.spacewarp_*` 在运行期免重编调整开关（每 45 帧轮询生效，如 `spacewarp_app_delta_mode`、`spacewarp_gpu_boost`、`spacewarp_overlay_mask`、`spacewarp_hands`、`spacewarp_hand_radius`、`spacewarp_force_const_depth` 等）。

完整部署、环境变量、实时日志与单元测试速查见 [docs/spacewarp/INTEGRATION-guide.md](docs/spacewarp/INTEGRATION-guide.md)。

### 1.4 能力边界与已知限制

**当前覆盖且表现稳定的场景：**
- 头部 6DoF 转动与平移重投影。
- 摇杆平滑移动、平滑转向以及 VRChat 角色缩放下的背景几何重投影（需 `WVD1` v2 外部位姿）。
- 自身双手在手柄 grip 3D 椭球范围内的挥动（不带动后方背景）。
- WayVR 等 OpenXR 3D Quad / Cylinder 浮窗的静止锁定与平滑拖拽防重影。
- 瞬移、切世界、斜裁剪镜面 Pass 等异常帧自动 `FRAME_SKIP`，避免整屏拉扯。

**当前不覆盖 / 固有边界：**
- **其他独立运动物体**：场景中其他玩家/NPC、车辆、粒子、骨骼动画等没有逐物体运动向量，会按所在像素深度跟随相机重投影，快速移动时可能出现轻微拖影。
- **半透明、镜面与未写深度特效**：玻璃、粒子、未写入深度缓冲的特效以及平面镜内部反射画面无法获得精确重投影深度。
- **解遮挡（Disocclusion）边缘伪影**：前景移开暴露的背景区域缺乏隐藏表面信息，属于单帧补帧固有局限；使用补丁版 DXVK 时可配合 `DXVK_WIVRN_DEPTH_FILTER=nearest` 减轻默认降采样膨胀光晕。
- **深度与位姿来源依赖**：原生 OpenXR 深度层本身不提供 `app_space_delta_pose`；不提交深度层的应用（如 VRChat）必须配合 `WVD1` v2 外部导出器（如补丁版 DXVK）。缺失真实深度时自动退化为恒定深度重投影。
- **手部运动向量近似**：基于手柄 grip 位姿的 3D 椭球混合，不包含逐指骨骼动画、整条手臂根部或长武器尖端的独立运动。
- **运行时与硬件约束**：依赖 `XR_FB_space_warp`（目前主要在 Quest 3 实测验证）；眼动追踪 FOV 裁剪激活时默认禁用 AppSW（`spacewarp_allow_cropped_fov = false`）。

## 2. 外部注视点支持（动态注视点编码 + 眼动透传）

面向没有原生眼动追踪的头显（如 Quest 3 搭配外置/开源眼动追踪模块），服务端内置本机回环 UDP 接收器（协议 `"WVGZ"`）：
- 32 字节小端数据包：`magic = "WVGZ"`、`version = 1`、`flags`（bit 0 = valid）、`timestamp_ns`（`CLOCK_MONOTONIC`）、视图空间（`-Z` 向前）四元数 `x, y, z, w`。
- 同一份注视方向同时驱动**服务端动态注视点编码中心**与 **`XR_EXT_eye_gaze_interaction` 眼动数据透传**（`wivrn_eye_tracker`）。
- 收到无效标志位或超过 `timeout-ms` 未收到数据时，自动清空并回退到默认编码中心。

在 `~/.config/wivrn/config.json` 中启用（完整说明见 [docs/configuration.md](docs/configuration.md)）：

```json
{
  "external-gaze": {
    "enabled": true,
    "port": 9021,
    "timeout-ms": 200
  }
}
```

## 3. Quest 3 延迟优化与其他扩展

- **低延迟管线调优（Quest 3 `eureka` 默认开启，支持 `debug.wivrn.*` 覆盖）**：
  - **MediaCodec 低延迟模式**（`decoder_low_latency`）：禁用输出重排，降低解码排队延迟。
  - **非阻塞 GPU 时间戳查询**（`nonblocking_gpu_query`）：统计查询未就绪时复用上一帧数值，不阻塞主渲染线程。
  - **晚帧选择**（`late_frame_selection`）：在 `xrWaitSwapchainImage` 之后再选取最新解码帧。
  - **自适应晚锁存（Late Latch）**：在 `xrWaitFrame` 之前按 VSync 网格睡眠，避开 HorizonOS Phase Sync 误判，并根据拒帧情况动态调整安全余量（半帧率模式下自动让位）。
  - **线程优先级提升**（`boost_thread_priority`）：提升应用、网络与解码线程调度优先级，并输出分段管线耗时诊断日志。
- **扩展刷新率**：在 Quest 3（HorizonOS ≥ 2.7）上补充枚举 `144 / 165 / 185 / 200 / 207 Hz`（开启 `debug.oculus.forceDisplayScaling=1` 时额外补充 `240 Hz`），并将自动刷新率上限限制在 `120 Hz` 以内（可通过 `debug.wivrn.extra_refresh_rates` 覆盖）。
- **Meta SDK 键盘透视**：基于 Meta 动态对象追踪与空间锚点支持 VR 内实体键盘透视，启用时自动请求 `USE_SCENE` 权限。

---

# About

WiVRn is an application that wirelessly streams a virtual reality game to a standalone VR headset from a <b>Linux</b> computer.

WiVRn support a wide range of VR devices:

| Headset | Supported | Notes |
|:--------:|:--------:|:--------:|
| Quest 1 | ✓ |  |
| Quest 2 | ✓ |  |
| Quest 3 | ✓ |  |
| Quest 3s | ✓ |  |
| Quest Pro | ✓ |  |
| Pico Neo 3 | ✓ |  |
| Pico 4 | ✓ |  |
| HTC Vive Focus 3 | ✓ | Laggy | 
| HTC Vive XR Elite | ✓ | Laggy |
| Samsung Galaxy XR | ✓ |  |
| Other Android VR | ? | Cannot know |
| Play for Dream | ✖ | https://github.com/WiVRn/WiVRn/issues/465 |
| Non-Android VR | ✖ | Not Android |
| Non-VR Android | ✖ | VR required |

<sup>A Linux client does exist, only for debugging. It has no audio or hardware decoding.</sup>

# Getting started


## PC Server/Dashboard

We recommend using native packages if available for your distribution:
- [Arch User Repository](https://aur.archlinux.org/packages/wivrn-dashboard)
- [Fedora](https://packages.fedoraproject.org/pkgs/wivrn/wivrn/)
- [Gentoo Guru](https://gitweb.gentoo.org/repo/proj/guru.git/tree/media-libs/wivrn)
- [NixOS](https://search.nixos.org/packages?show=wivrn)
- [Ubuntu PPA](https://launchpad.net/~lvra/+archive/ubuntu/wivrn)

For OpenVR and Steam compatibility, you also need a compatibility library such as [xrizer](https://github.com/Supreeeme/xrizer/) or [OpenComposite](https://gitlab.com/znixian/OpenOVR/).

A Flatpak is available on Flathub for all distributions:

[![Flathub](https://flathub.org/api/badge)](https://flathub.org/apps/io.github.wivrn.wivrn)

The Flatpak contains both xrizer and OpenComposite.

Note that due to Flatpak sandboxing, some features such as support for SteamVR tracked (Lighthouse) devices, or virtual gamepad/keyboard/input devices forwarded from the headset, may not be available.

## Headset Client/App

Follow the wizard in the PC dashboard to install the client on your VR headset.

It should either lead you to the [Meta Store](https://www.meta.com/experiences/7959676140827574/) (for Meta Quest headsets) or to download the correct APK (for other headsets).

> [!WARNING]
> The VR client and PC server must use the same WiVRn protocol. For development builds, compare the full version string, including the Git commit suffix (for example, `26.8-42-g1234afe`); the release prefix alone (for example, `26.8`) does not identify the build.

> [!TIP]
> If the headset fails to connect to the computer, see [troubleshooting](#troubleshooting).



# Usage

## Running

### Prerequisites
Avahi must be running:
```bash
systemctl enable --now avahi-daemon
```

On SteamOS, the Avahi configuration needs to be modified to allow user services such as WiVRn to publish services on the network; see https://github.com/WiVRn/WiVRn/issues/1001#issuecomment-4940906113 for instructions on how to do so.

- If a firewall is installed, open port 5353/UDP for Avahi and ports 9757/UDP+TCP for WiVRn.
- For example, if using UFW run `ufw allow 5353/udp` and `ufw allow 9757`.

### Start the PC server process
The graphical frontend is listed as "WiVRn server" in the application list, and is `wivrn-dashboard` on command line. On first start, a wizard will guide you through the initial steps.

The actual server for headless usage is `wivrn-server`. When installed through your distribution's package manager, a systemd user service named `wivrn` is also installed, which can be enabled to automatically start on login with `systemctl --user enable --now wivrn`.

For Steam games, depending on the installation method, you may need to set launch options in the Steam properties for each game you want to run. Either the dashboard or command line output will display the launch command if it is required.

### Start the headset application
On the headset, when installed from the store, simply start `WiVRn`. If you installed the app via the dashboard, or manually via `adb`, it will be in an "unknown sources" section.

On first start, it will ask if you want to enable some features such as microphone, hand tracking, eye tracking, etc., as they will require permissions to be granted. It is possible to grant those later from the Settings tab.

It is highly recommended to use default settings and only tweak them if you experience issues.

### Connect to the server
The headset application will start on a server list. Your computer should be visible and have a connect button. Simply click it to start streaming.

When the headset is connected, wivrn-server sets the OpenXR and OpenVR configuration to use WiVRn. Thus, applications will only be able to run in VR once the headset connection is established. The configuration is reverted once the connection ends and all running VR applications are closed. 

The headset connection also triggers the creation of a virtual speaker and, if enabled in the headset app settings, a microphone. You will have to set them as the default output and input devices in your system audio configuration. This setting persists to future sessions until you change the defaults to other devices.

### Start an application
When the headset is connected and no XR application is running, it will show an application launcher. Applications in that list are sourced from:
- Steam games that are flagged as VR. Steam may need to be restarted for the list to be updated when new games are installed.
- .desktop files that contain `X-WiVRn-VR` in the `Categories` section. Files are searched in [standard locations](https://specifications.freedesktop.org/desktop-entry/latest/file-naming.html#desktop-file-id) which usually include `~/.local/share/applications` and `/usr/share/applications/`.

You can set an application to be started automatically when your headset is connected, in the dashboard settings or [manually](docs/configuration.md#application).

## Steam Flatpak
Flatpak applications are only able to access the Flatpak version of WiVRn.

If you're using the Steam Flatpak, you'll need to grant read only access to the following paths:

```bash
flatpak override \
  --filesystem=xdg-run/wivrn:ro \
  --filesystem=xdg-data/flatpak/app/io.github.wivrn.wivrn:ro \
  --filesystem=/var/lib/flatpak/app/io.github.wivrn.wivrn:ro \
  --filesystem=xdg-config/openxr:ro \
  --filesystem=xdg-config/openvr:ro \
  com.valvesoftware.Steam
```

When using a user installation of flatpak Steam, use `override --user` instead of `override`.

The same overrides should work for other VR applications distributed as Flatpaks.

# Building

See [building](docs/building.md) for building the [dashboard](docs/building.md#dashboard), [server (PC)](docs/building.md#server-pc), and [client (headset)](docs/building.md#client-headset)


# Configuration
Most settings are controlled through the headset app, while the server has configuration for items that are specific to the server. Use the dashboard to edit the latter, or see [configuration](docs/configuration.md) for editing it manually.

# Troubleshooting
<details><summary>My computer is not seen by the headset</summary>

If the server list is empty in the headset app:
- Make sure your computer is connected on the same network as your headset
- Check that avahi is running with `systemctl status avahi-daemon`, if it is not, enable it with `systemctl enable --now avahi-daemon`
- If you have a firewall, check that port 5353 (UDP) is open</details>

<details><summary>My headset does not connect to my computer</summary>
  
- If you have a firewall, check that port 9757 (UDP and TCP) is open
- If the app reports an incompatible server protocol, compare the full version shown in the headset app's About screen with the server's startup log. Package metadata may show only the release prefix. For development builds, use client and server built from the same source revision. If multiple builds are installed, make sure you start the intended server.</details>

<details><summary>How do I use a wired connection manually?</summary>

- Make sure the WiVRn Server is installed and running on your computer
- Make sure you have the WiVRn app installed on your headset
- After starting the "WiVRn Server" on your computer and ensuring your device is connected to your PC via cable, run the following in your terminal (Note: using `adb` on some devices may require developer mode to be enabled):
   - ```bash
      adb reverse tcp:9757 tcp:9757
      adb shell am start -a android.intent.action.VIEW -d "wivrn+tcp://localhost" org.meumeu.wivrn
      ```
   - Depending on your install type, you may need to replace `org.meumeu.wivrn` (Meta Store install) with:
      - `org.meumeu.wivrn.github` for [releases](https://github.com/WiVRn/WiVRn/releases) on Github
      - `org.meumeu.wivrn.github.nighly` for Github nightlies (wirvn-apk [repository](https://github.com/WiVRn/WiVRn-APK/releases))
      - `org.meumeu.wivrn.github.testing` for Github CI builds
      - `org.meumeu.wivrn.local` for developer builds
- You can now continue the pairing process as documented in the running section.</details>

<details><summary>How do I see server logs when using the dashboard?</summary>

- Click **Troubleshoot > Open server logs**
- Or, navigate to `${XDG_STATE_HOME}/wivrn/wivrn-dashboard`
  - In other words, on common setups, the dashboard writes logs to `~/.local/state/wivrn/wivrn-dashboard`
  - For WiVRn Flatpak, the dashboard writes logs to `~/.var/app/io.github.wivrn.wivrn/.local/state/wivrn/wivrn-dashboard`</details>

<details><summary>My NVIDIA GPU P-State is limited to P2 instead of reaching the highest P0 while using the NVIDIA NVENC encoder</summary>
    
- See [nvenc](docs/nvenc.md) for troubleshooting.</details>

<details><summary>I have high motion latency, black borders following my view, hear corrupted audio or see a corrupted, pixelated image</summary>

- When connecting through USB, make sure the headset isn't connected through WiFi (switch off WiFi)
- Reset the settings using the button at the bottom of the settings tab
- Try switching to software encoding
- Decrease the bitrate
- Decrease the resolution in the WiVRn app
- Connect through USB or use a better WiFi router.

Note: WiVRn isn't properly optimized for NVIDIA GPUs due to the lack of developers with NVIDIA hardware. Motion latency may be significantly worse at rendering resolutions higher than default.</details>

# Community Support

We are available on either **Discord** or **Matrix space**:

[![LVRA Discord](https://img.shields.io/discord/1065291958328758352?style=for-the-badge&logo=discord)](https://discord.gg/EHAYe3tTYa) [![LVRA Matrix](https://img.shields.io/matrix/linux-vr-adventures:matrix.org?logo=matrix&style=for-the-badge)](https://matrix.to/#/#linux-vr-adventures:matrix.org)

Please use the `wivrn` chat room for questions or issues specific to WiVRn.


# Contributing

## Translations

See [translating](docs/translating.md) for procedure.


# Credits
WiVRn uses the following software:
- [ambientCG](https://ambientcg.com/)
- [Avahi](https://www.avahi.org/)
- [Boost.Locale](https://github.com/boostorg/locale)
- [Boost.PFR](https://github.com/boostorg/pfr)
- [CLI11](https://github.com/CLIUtils/CLI11)
- [Dear ImGui](https://github.com/ocornut/imgui)
- [fastgltf](https://github.com/spnda/fastgltf)
- [ffmpeg](https://ffmpeg.org/) optional, for hardware encoding on AMD/Intel
- [FreeType](https://freetype.org/)
- [glm](http://glm.g-truc.net/)
- [HarfBuzz](https://harfbuzz.github.io/)
- [librsvg](https://wiki.gnome.org/Projects/LibRsvg)
- [Monado](https://monado.freedesktop.org/)
- [nvenc](https://developer.nvidia.com/nvidia-video-codec-sdk) optional, for hardware encoding on NVIDIA
- [qCoro](https://qcoro.dev/)
- [Qt 6](https://www.qt.io/) optional, for the dashboard
- [spdlog](https://github.com/gabime/spdlog)
- [VulkanMemoryAllocator](https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator)
- [WebXR input profiles](https://www.npmjs.com/package/@webxr-input-profiles/motion-controllers)
- [x264](https://www.videolan.org/developers/x264.html) optional, for software encoding
