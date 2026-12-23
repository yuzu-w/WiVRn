# WiVRn SpaceWarp Avatar MV Tagger（Unity UPM + NDMF 插件）

这是一个标准的 **Unity UPM 包 + NDMF（Non-Destructive Modular Framework）自动构建插件**，用于配合本仓库的 **WiVRn Application SpaceWarp（`WVD1` v3）** 与补丁版 **DXVK（`vrchat-dfr-linux`）**，为 VRChat 自身 Avatar 提供逐顶点精确动态运动向量（Residual Motion Vectors）。

## 0.2.0 预览版的相机诊断

1. 在 Unity 中启用 `Tools → WiVRn SpaceWarp → Tag VRChat Camera Globals (Diagnostic)`。该选项默认关闭，保存在当前用户的 EditorPrefs 中，对后续构建生效。
2. 选中 Avatar 根节点，运行同一菜单下的 `Dry-Run Audit Selected Avatar Shaders`。检查 Console 中是否有 `Camera tag failed`。检测到生成失败时会尝试仅保留原有 MV 标记。不同 Pass 或条件编译分支里的同名声明仍可能导致个别变体编译失败。
3. 用 PC 版 Build & Test 重新构建 Avatar。已有的 Avatar 包不会自动获得相机标记。实验结束后关闭菜单选项，再构建即可恢复原版标记。
4. 配合 DXVK 0011，打开 `DXVK_WIVRN_DEPTH=1 DXVK_WIVRN_AVATAR_MV=1 DXVK_WIVRN_DEPTH_LOG=1`。检查 `/dev/shm/wivrn_ext_depth.status` 的 `vrc_*` 和 `pass[]`。日志含世界坐标，测试后可以关闭深度日志。

扩展仅在 D3D11 顶点着色器中引用六个 [VRChat 全局变量](https://creators.vrchat.com/worlds/udon/vrc-graphics/vrchat-shader-globals/)，不向材质 Properties 添加这些变量。保留 `_WiVRnMvTag = 0`。DXVK 只记录观测值，既不替换主眼矩阵，也不丢弃复制体或为倒影生成 MV。模式全零也可能来自自定义相机。

## 为什么需要这个插件？

VRChat（Unity 2022.3 Built-in RP / DX11）不向 OpenXR 提交深度或运动向量层。通过本插件在 Avatar 上传构建期**非破坏性地**向 Avatar 使用的所有 Shader 顶点着色器埋入反 DCE 特征常量，DXVK 在将 DXBC 编译为 SPIR-V 时即可 100% 精确识别自身 Avatar 的绘制调用，并在 GPU 端按静态 `(IndexBufferID, StartIndexLocation, IndexCount, BaseVertexLocation, Eye)` 缓存历史蒙皮顶点，重放输出低分辨率（`384×384`）动态残差运动向量，彻底解决挥手、手指、长袖、发丝、裙摆和全身追踪在 SpaceWarp 补帧下的重影/拉扯问题。

## 主要特性

- **完全非破坏性**：不修改原项目中的 `Assets/` 或 `Packages/` 下的任何 `.shader` / `.hlsl` / `.mat` / `.anim`；克隆后的临时着色器统一生成在 `Assets/__WiVRnSpaceWarpTemp__/Shaders/`。
- **自动覆盖衣柜切换与 140+ 材质**：扫描 Avatar 下所有启用/隐藏 `Renderer` **以及** `VRCAvatarDescriptor` 全部 Playable Layers（FX / Gesture / Action / Base / Additive）中所有带材质切换关键帧（`PPtrCurve`）的 `AnimationClip`。
- **兼容主流 VRChat Shader 生态**：
  - 自动在 NDMF `BuildPhase.Optimizing`（Modular Avatar、VRCFury、AAO 之后）运行，同时挂载高优先级 `IVRCSDKPreprocessAvatarCallback`（`callbackOrder = 20000`）幂等兜底，确保 Poiyomi 自动锁 Shader 后仍被正确打标。
  - 支持 LilToon（含 `LIL_V2F_POSITION_CS` 宏与跨 `Packages/` 深层 `#include`）、Poiyomi、UTS2、Surface Shader 与自定义 HLSL Shader。
  - 自动跳过 `ShadowCaster`、`ForwardAdd`、`Meta`、`ZWrite Off`、Geometry Shader（如 LilToon Fur）与默认描边 Pass。
- **跨平台安全（PC + Quest）**：注入代码使用 `#if defined(SHADER_API_D3D11)` 包裹，对 Quest Android 构建零影响；PC 端运行时属性 `_WiVRnMvTag = 0.0`，视觉零误差、零 Shader Keyword 开销、不影响 VRChat Performance Rank。
- **共享 Mesh 自动去重**：若同一 Avatar 上有多个独立 `Renderer` 引用同一 `Mesh`（例如左右对称耳环各自挂一个 `MeshRenderer`），构建期自动克隆使每个 `Renderer` 拥有独立静态 `IndexBuffer` 句柄。
- **编译错误自动回退**：生成 Shader 编译失败时自动回退原 Shader 并打印控制台警告，绝不阻断 Avatar 上传。

## 安装方式（Unity 2022.3 / VCC）

### 方式 A：通过 Unity Package Manager 本地安装（推荐）
1. 在 Unity 菜单打开 `Window -> Package Manager`。
2. 点击左上角 `+ -> Add package from disk...`。
3. 选择本目录中的 `package.json`（`<WiVRn仓库>/unity-spacewarp-avatar/package.json`）。

### 方式 B：通过 `Packages/manifest.json` 引用
在 VRChat Avatar 工程的 `Packages/manifest.json` 的 `dependencies` 中添加：
```json
"io.github.wivrn.spacewarp-avatar": "file:/path/to/WiVRn/unity-spacewarp-avatar"
```

## 使用说明

1. 安装后默认已开启自动构建打标（菜单 `Tools -> WiVRn SpaceWarp -> Auto-Tag Avatars on Build`），直接正常构建/上传 Avatar 即可，无需手动挂载组件。
2. 如需针对单个 Avatar 单独控制开关、描边 Pass 打标或详细日志，可在 Avatar 根节点添加可选组件 `WiVRn SpaceWarp -> Avatar MV Tagger Config`（已实现 `IEditorOnly` 且构建期自动剥离，不会触发 VRCSDK 脚本拦截）。
3. 上传前可选中 Avatar 根节点，点击菜单 `Tools -> WiVRn SpaceWarp -> Dry-Run Audit Selected Avatar Shaders`，在不改动任何材质的情况下先检查全部 Shader 的注入和编译结果。
4. 随时可通过 `Tools -> WiVRn SpaceWarp -> Clean Generated Temp Shaders` 清理 `Assets/__WiVRnSpaceWarpTemp__` 缓存目录。

## 锁定二进制契约（v1，与 DXVK 对齐）

在每个符合条件的 `ForwardBase` 顶点着色器输出 `SV_POSITION` 前（`#if defined(SHADER_API_D3D11)`）注入：

```hlsl
uniform float _WiVRnMvTag; // 属性默认 0.0
o.<pos>.x += _WiVRnMvTag * (asfloat(0x3F57564Du) + unity_ObjectToWorld[0].x);
o.<pos>.y += _WiVRnMvTag * (asfloat(0x3F535731u) + UNITY_MATRIX_VP[0].x);
```

- `0x3F57564Du`（`0.8411606f`）：标识并暴露 `unity_ObjectToWorld` 所在 VS Constant Buffer 槽与偏移。
- `0x3F535731u`（`0.8255492f`）：标识并暴露 `UNITY_MATRIX_VP`（或 SPI `unity_StereoMatrixVP`）所在 VS Constant Buffer 槽与偏移（`passKind = 0`）。
- `0x3F535732u`（`0.82554924f`）：可选描边 Pass 标识（`passKind = 1`）。
