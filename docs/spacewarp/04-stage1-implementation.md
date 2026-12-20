# Stage 1 Implementation: `XR_FB_space_warp` Client Pipeline

- **Status**: `DONE` (implemented & build-verified across all 3 client targets with `WIVRN_WERROR=ON`; ready for `@verifier` review and Quest 3 on-device calibration)
- **Timestamp**: `2026-12-19T16:05:12+09:00` (`2026-12-19T07:05:12Z`)
- **Owner**: `xr-spacewarp-arch`
- **Base Commit**: `f3c19410d0160e2b86305fea99d7988a5636da48` + preserved pre-existing staged diff in `client/scenes/stream.{h,cpp}` + Stage 0 half-FPS working-tree edits (`docs/spacewarp/00-stage0-half-fps.md`)
- **Design Blueprint**: `docs/spacewarp/01-stage1-xr-spacewarp-design.md` (verified by `@verifier` in board #17)
- **Stage 2 Protocol Reference**: `docs/spacewarp/02-stage2-server-protocol-design.md`

---

## 1. Summary of Implemented Architecture

Stage 1 delivers the complete client-side `XR_FB_space_warp` (AppSW) pipeline for WiVRn, operating with a **constant-depth camera motion vector** pass (default `2.0 m`) whenever `fps_divider > 1`, the OpenXR runtime exposes `XR_FB_space_warp`, and `spacewarp_enabled` is true:

1. **Extension & System Discovery**: Requests `XR_FB_SPACE_WARP_EXTENSION_NAME` as an optional OpenXR extension, queries `XrSystemSpaceWarpPropertiesFB` clamped against `graphicsProperties.maxSwapchainImageWidth/Height`, and logs support + recommended MV extent at startup.
2. **Safe Composition Layer `next`-Chaining**: `scene::layer` stores `space_warp_views` alongside `depth_views`; `scene::render_end()` resets `color.next = nullptr` and prepends both `XrCompositionLayerDepthInfoKHR` and `XrCompositionLayerSpaceWarpInfoFB` without overwriting existing chains.
3. **Combined Single-Pass MV + Depth RenderPass**:
   - Negotiates MV (`VK_FORMAT_R16G16B16A16_SFLOAT`) and Depth (`D32_SFLOAT` → `D24_UNORM_S8_UINT` → `X8_D24_UNORM_PACK32` → `D32_SFLOAT_S8_UINT` → `D16_UNORM`, clamping `farZ <= 100 m` for `D16_UNORM`) against both `xrEnumerateSwapchainFormats` and Vulkan `optimalTilingFeatures`.
   - Creates both OpenXR swapchains via unchanged `xr::swapchain` (2 array layers, `1` sample, no foveation FDM, no `TRANSFER_DST`/`STORAGE` flags).
   - Uses a single 2-attachment `VkRenderPass` (`eDontCare`/`eStore`, `eColorAttachmentOptimal` + `eDepthStencilAttachmentOptimal`, explicit `EXTERNAL → 0` and `0 → EXTERNAL` dependencies) and a vertex-less fullscreen triangle (`client/shaders/spacewarp.glsl`) writing uniform Standard-Z depth via fixed-function `gl_Position.z = pc.mv_scale.w` (preserving Adreno UBWC depth compression) and camera motion vectors `outMotionVector = vec4((cur_ndc - prev_ndc) * pc.mv_scale.xyz, 0.0)`.
   - Uses double-precision (`glm::dmat4`/`glm::dquat`) relative eye transforms, explicit `(w, x, y, z)` quaternion construction (avoiding the existing `glm_cast(const glm::quat &)` bug in `client/utils/glm_cast.h:29`), and direct view-space unprojection.
4. **RAII Swapchain Guard & 11-Trigger `FRAME_SKIP_BIT` State Machine**:
   - Move-only `stream_spacewarp::acquired_frame` guarantees rollback on partial swapchain acquisition failure or mid-frame exceptions.
   - Implements all 11 `XR_COMPOSITION_LAYER_SPACE_WARP_INFO_FRAME_SKIP_BIT_FB` triggers (first frame, history reset / resume / unfocused, repeated frame preserving last unique history, dropped/non-monotonic `frame_index` or display-time jump, recenter `XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING`, `height_offset` change, pose jump > `0.5 m` or > `45°`, invalid/non-finite pose/FOV or mismatched/missing eye handles, cropped-FOV / swapchain / passthrough alpha transitions, Stage 2 `depth.discontinuity`, and debug `spacewarp_debug_force_skip`).
5. **Live Calibration Properties (`~1 Hz` polling on Android)**:
   - `stream_spacewarp::poll_live_properties()` is called unconditionally on every rendered frame before evaluating `submit_spacewarp`, allowing live A/B toggling and sign/axis calibration via `adb shell setprop debug.wivrn.spacewarp_*` without rebuilding or reconnecting.

---

## 2. Modified & Created Files

### 2.1 Created Files (3 files, 1,187 lines)

| File | Lines | Purpose |
|---|---:|---|
| `client/shaders/spacewarp.glsl` | 91 | Vertex-less fullscreen triangle GLSL 450 shader (`#ifdef VERT_SHADER` / `#ifdef FRAG_SHADER`, 128 B push constants); compiled automatically by `client/CMakeLists.txt` `GLOB_RECURSE` into `spacewarp.vert.spv` and `spacewarp.frag.spv` |
| `client/scenes/stream_spacewarp.h` | 182 | Public Stage 1 + Stage 2 hook API (`stream_spacewarp`, `depth_encoding`, `depth_input`, `frame_input`, move-only RAII `acquired_frame`, `poll_live_properties()`, `acquire()`, `record()`, `reset_history()`) |
| `client/scenes/stream_spacewarp.cpp` | 914 | Format negotiation, swapchain creation, combined 2-attachment RenderPass, packed depth-stencil `eDepth \| eStencil` aspect handling, pre-record lazy `(mv_idx, depth_idx, view)` framebuffer cache, double-precision reprojection math, 11-trigger `FRAME_SKIP_BIT` state machine, live Android property polling |

### 2.2 Modified Files (9 files under `client/`)

| File | Key Symbols / Lines | Summary of Changes |
|---|---|---|
| `client/application.cpp` | `application::initialize()` (`L1407`, `L1494-L1504`) | Added `XR_FB_SPACE_WARP_EXTENSION_NAME` to `opt_extensions`; logged SpaceWarp support and recommended MV extent |
| `client/xr/system.h` | `xr::system` (`L67-L70`, `L103`, `L108-L109`) | Added `space_warp_supported_`, `space_warp_properties_`, `space_warp_properties()`, `space_warp_supported()`, `space_warp_recommended_extent()` |
| `client/xr/system.cpp` | `xr::system::system()` (`L79-L104`), getters (`L337-L340`, `L406-L417`) | Queried `XrSystemSpaceWarpPropertiesFB` guarded by `inst.has_extension(XR_FB_SPACE_WARP_EXTENSION_NAME)`, clamped width/height against `graphicsProperties.maxSwapchainImageWidth/Height` when `> 0`, set `space_warp_supported_` iff both dimensions `> 0` |
| `client/scene.h` | `scene::layer` (`L142-L143`), `scene::set_space_warp()` (`L228`) | Added `space_warp_views` (`inplace_vector<XrCompositionLayerSpaceWarpInfoFB, max_views>`) and `set_space_warp(std::span<const XrCompositionLayerSpaceWarpInfoFB>)` |
| `client/scene.cpp` | `scene::set_space_warp()` (`L399-L405`), `scene::render_end()` (`L425-L440`) | Implemented `set_space_warp()` and safe `color.next` prepend chaining for both `depth_views` and `space_warp_views` |
| `client/utils/env.h` | `env<float>()` (`L23`, `L84-L102`) | Added `<cmath>` and `template <> inline std::optional<float> env(std::string_view)` with `std::isfinite` validation (for `boost::pfr` `hmd_traits` float overrides & live polling) |
| `client/hmd_traits.h` | `hmd_traits` (`L68-L75`) | Added `spacewarp_enabled`, `spacewarp_mv_flip`, `spacewarp_const_depth_m`, `spacewarp_near_z`, `spacewarp_far_z`, `spacewarp_allow_cropped_fov`, `spacewarp_debug_force_skip` (auto-parsed from `debug.wivrn.*` on Android and `WIVRN_*` on Linux via `client/hmd_traits.cpp`) |
| `client/scenes/stream.h` | `scenes::stream` (`L32`, `L133-L135`, `L320`) | Included `stream_spacewarp.h`; added `std::optional<stream_spacewarp> spacewarp`, `bool spacewarp_init_failed = false`, `std::atomic<bool> spacewarp_discontinuity = false`, `void ensure_spacewarp(bool enable)` (all Stage 0 members preserved) |
| `client/scenes/stream.cpp` | `on_unfocused()` (`L614-L615`), `render()` (`L1060-L1061`, `L1144-L1148`, `L1405-L1457`, `L1530-L1531`, `L1591-L1592`), `setup()` (`L1745-L1747`), `ensure_swapchain()` (`L1800`), `ensure_spacewarp()` (`L1813-L1836`), `on_xr_event()` (`L1956`) | Lifecycle creation/teardown before `session.begin_frame()`, unconditional `poll_live_properties()`, GUI/cropped-FOV gating, per-eye frame-index/null-handle check, RAII acquire/record/release, `set_space_warp(*space_warp_info)`, discontinuity marking on setup/swapchain/recenter/unfocus (all Stage 0 edits & pre-existing staged diff preserved intact) |

### 2.3 Intentionally Unmodified Files
- **`client/xr/swapchain.{h,cpp}`**: Zero edits required (`xr::swapchain` already selects `SAMPLED_BIT | COLOR_ATTACHMENT_BIT` vs `SAMPLED_BIT | DEPTH_STENCIL_ATTACHMENT_BIT` from `vk::Format`).
- **`client/CMakeLists.txt`**: Zero edits required (`CONFIGURE_DEPENDS` globs automatically discovered `scenes/stream_spacewarp.cpp` and `shaders/spacewarp.glsl`).
- **`common/*`, `server/*`, `tools/*`**: Untouched by Stage 1 client implementation.

---

## 3. Exact Stage 2 Hook API Exposed by `stream_spacewarp`

Stage 2 (`client/scenes/stream_spacewarp.*` + `client/shaders/spacewarp_depth.frag.glsl`) plugs real per-pixel depth maps from the server into Stage 1 with zero changes to `scene`, `xr::system`, `xr::swapchain`, or the `RenderPass` / `Framebuffer` / `acquired_frame` machinery:

### 3.1 Public Types & Methods (`client/scenes/stream_spacewarp.h`)

```cpp
class stream_spacewarp
{
public:
	static constexpr uint32_t view_count = 2;

	enum class depth_encoding : uint32_t
	{
		constant_meters = 0,    // Stage 1: constant depth plane (depth_input.const_depth_m)
		d16_log_depth = 1,      // Stage 2: R16_UNORM 2-layer log-quantized depth
		d16_unorm_standard = 2, // Stage 2: R16_UNORM 2-layer standard-Z [0, 1] depth
	};

	struct depth_input
	{
		depth_encoding mode = depth_encoding::constant_meters;
		std::array<float, view_count> near_z{0.05f, 0.05f};
		std::array<float, view_count> far_z{1000.0f, 1000.0f};
		float min_depth = 0.0f;
		float max_depth = 1.0f;
		float const_depth_m = 2.0f;
		bool discontinuity = false;

		// Stage 2 sampled 2-layer R16_UNORM depth texture (null in Stage 1)
		vk::ImageView image_view = nullptr;
		vk::Sampler sampler = nullptr;
	};

	struct frame_input
	{
		uint64_t frame_index = 0;
		bool eye_frames_match = true;
		bool repeated_frame = false;
		XrTime predicted_display_time = 0;
		XrDuration predicted_display_period = 0;
		uint32_t fps_divider = 2;
		float height_offset = 0.0f;
		bool cropped = false;
		bool use_alpha = false;
		bool external_discontinuity = false;

		std::array<XrPosef, view_count> pose{};
		std::array<XrFovf, view_count> fov{};
		XrPosef app_space_delta_pose{
		        .orientation = {0.0f, 0.0f, 0.0f, 1.0f},
		        .position = {0.0f, 0.0f, 0.0f},
		};
		depth_input depth{};
	};

	class acquired_frame { /* move-only RAII: mv_index(), depth_index(), release() */ };

	XrExtent2Di extent() const;
	vk::Format mv_format() const;
	vk::Format depth_format() const;
	bool live_enabled() const;

	void poll_live_properties();
	void reset_history();
	acquired_frame acquire();
	std::array<XrCompositionLayerSpaceWarpInfoFB, view_count> record(
	        vk::raii::CommandBuffer & cmd,
	        const acquired_frame & acquired,
	        const frame_input & input);
};
```

### 3.2 Shared 128 B Push-Constant ABI (`client/shaders/spacewarp.glsl` & `stream_spacewarp.cpp`)

| Offset | Size | Field | Stage 1 Meaning | Stage 2 Meaning |
|---:|---:|---|---|---|
| `0` | 64 B | `mat4 prev_clip_from_cur_view` | `P_prev * T_{prev<-cur}` (computed in `glm::dmat4`, cast to `glm::mat4`) | Identical |
| `64` | 16 B | `vec4 cur_tan_lr_tb` | `(tan(L), tan(R), tan(U), tan(D))` | Identical |
| `80` | 16 B | `vec4 depth_params` | `(near_z, far_z, clamped_const_d, log2(far_z / near_z))` | Identical (`depth_params.w = log2(far_z / near_z)` ready for `d16_log_depth` decode `d = zn * exp2(u * depth_params.w)`) |
| `96` | 16 B | `vec4 mv_scale` | `(scale_x, scale_y, scale_z, const_ndc_z)` | `(scale_x, scale_y, scale_z, 0.0f)` — **critical Stage 2 contract**: `pc.mv_scale.w == 0.0f` whenever `depth_mode != constant_meters`, guaranteeing shared `spacewarp.vert` emits `gl_Position.z = 0.0` (never clipped against `[0, 1]`) before `spacewarp_depth.frag` writes `gl_FragDepth` |
| `112` | 4 B | `uint view_index` | `0` (left) or `1` (right) | Array layer index for `sampler2DArray` depth lookup |
| `116` | 4 B | `uint depth_mode` | `0` (`constant_meters`) | `1` (`d16_log_depth`) or `2` (`d16_unorm_standard`) |
| `120` | 4 B | `uint flags` | Bit `0` = `frame_skip` | Identical |
| `124` | 4 B | `uint reserved` | `0` | Reserved for Stage 2/3 flags |

### 3.3 Minimal Stage 2 Wiring Checklist
1. Add `client/shaders/spacewarp_depth.frag.glsl` (reusing `spacewarp.vert`, adding `layout(set = 0, binding = 0) uniform sampler2DArray uDepthTex;` and writing `gl_FragDepth = z_ndc_cur`).
2. Add `pipeline_layout_depth`, `descriptor_set_layout_depth`, and `pipeline_depth` alongside `pipeline_const` inside `stream_spacewarp` (binding `pipeline_depth` when `input.depth.mode != depth_encoding::constant_meters && input.depth.image_view && input.depth.sampler`, falling back cleanly to `pipeline_const` if depth is absent).
3. Populate `sw_input.depth` from the decoded `wivrn::spacewarp_depth_header` + uploaded 2-layer `R16_UNORM` depth image in `scenes::stream::render()`, and set `sw_input.depth.discontinuity` on scene cuts / stale depth fallback.

---

## 4. Build Verification (`WIVRN_WERROR=ON`)

All three client build directories were confirmed to have `WIVRN_WERROR:BOOL=ON` in their `CMakeCache.txt` and built cleanly with **0 errors and 0 warnings**:

| Target | Command | Toolchain / OpenXR | Verified Artifacts Compiled & Linked | Result |
|---|---|---|---|---|
| **Linux Desktop Client** (`Debug`, `WIVRN_WERROR=ON`) | `cmake --build build-client` | GCC/Clang host, Vulkan 1.4.370, system OpenXR 1.1.60 | `spacewarp.vert.spv`, `spacewarp.frag.spv`, `stream_spacewarp.cpp.o`, `stream.cpp.o`, `system.cpp.o`, `scene.cpp.o`, `application.cpp.o`, `hmd_traits.cpp.o` → `build-client/bin/wivrn` | **PASS** (exit 0, 0 warnings) |
| **Android `arm64-v8a` Debug** (`WIVRN_WERROR=ON`, `__ANDROID__`) | `/home/yuzu/Android/Sdk/cmake/3.31.5/bin/ninja -C .cxx/Debug/176o5b2l/arm64-v8a` | Android NDK 29.0.14206865 Clang, API 31, OpenXR 1.1.59 | `spacewarp.vert.spv`, `spacewarp.frag.spv`, `stream_spacewarp.cpp.o`, `stream.cpp.o`, `system.cpp.o`, `scene.cpp.o`, `application.cpp.o`, `hmd_traits.cpp.o` → `build/intermediates/cxx/Debug/176o5b2l/obj/arm64-v8a/libwivrn.so` | **PASS** (exit 0, 0 warnings) |
| **Android `arm64-v8a` RelWithDebInfo** (`WIVRN_WERROR=ON`, `-DNDEBUG`, `__ANDROID__`) | `/home/yuzu/Android/Sdk/cmake/3.31.5/bin/ninja -C .cxx/RelWithDebInfo/4u1im2a3/arm64-v8a` | Android NDK 29.0.14206865 Clang, API 29, OpenXR 1.1.59 | `spacewarp.vert.spv`, `spacewarp.frag.spv`, `stream_spacewarp.cpp.o`, `stream.cpp.o`, `system.cpp.o`, `scene.cpp.o`, `application.cpp.o`, `hmd_traits.cpp.o` → `build/intermediates/cxx/RelWithDebInfo/4u1im2a3/obj/arm64-v8a/libwivrn.so` | **PASS** (exit 0, 0 warnings) |

### 4.1 Host APK Packaging Commands (Run Outside Sandbox on Host)

Per `build.gradle` (`assembleDebug`, `assembleRelease`, `assembleReleaseDebuggable`, `assembleDebugWithValidationLayer`):

```bash
# Debug APK (recommended for Stage 1 testing)
./gradlew assembleDebug --offline

# RelWithDebInfo-style debuggable APK (optimized native code + adb logcat)
./gradlew assembleReleaseDebuggable --offline

# Vulkan validation-layer APK (run once to verify zero Vulkan/OpenXR validation errors!)
./gradlew assembleDebugWithValidationLayer --offline
```

---

## 5. Quest 3 On-Device Verification & MV Sign Calibration Guide

### 5.1 Pre-Flight & `adb logcat` Verification

1. Install the APK on Quest 3 (`adb install -r build/outputs/apk/debug/WiVRn-debug.apk`).
2. Start logcat filtering before launching WiVRn:
   ```bash
   adb logcat -c
   adb logcat -s WiVRn:I Vulkan:W OpenXR:W | grep -iE "space_warp|spacewarp|Half-rate|Full-rate|validation|error"
   ```
3. Launch WiVRn on Quest 3 and verify startup log:
   - Expected: `SpaceWarp (XR_FB_space_warp) support: true (recommended <W>x<H>)` (typically `1032x1056` or similar on Quest 3).
4. In WiVRn Settings → Video:
   - Set **Refresh Rate** to a fixed value (e.g., `90 Hz` or `120 Hz`; must not be `Auto`).
   - Enable **Application SpaceWarp** (`fps_divider = 2`).
5. Connect to a WiVRn server and verify stream startup logs:
   - `Half-rate mode enabled (fps_divider=2): disabling late_frame_selection and late_latch`
   - `Initialized XR_FB_space_warp: <W>x<H>, MV=R16G16B16A16Sfloat (... images), Depth=D32Sfloat (... images)`
   - **Zero** `XR_FB_space_warp frame render failed`, `Disabling XR_FB_space_warp`, or Vulkan/OpenXR validation errors.
6. Confirm with **OVR Metrics Tool** (enable *Application SpaceWarp* & *FPS* graphs):
   - Compositor runs at `90 Hz` (or `120 Hz`), app submits at `45 Hz` (or `60 Hz`), and OVR Metrics Tool confirms **AppSW Active**.

### 5.2 60-Second Live MV Sign & Scale Calibration (`adb shell setprop`)

Because `spacewarp_enabled` defaults to `true`, `stream_spacewarp` initializes automatically whenever `fps_divider > 1` and polls Android properties roughly every `45` rendered frames (`~1 s` at `45 fps`). **No rebuild or reconnect is needed** between tests!

> **Note on `spacewarp_enabled`**: If `debug.wivrn.spacewarp_enabled` is left at its default (`true`) at startup, toggling it between `false` and `true` via `adb shell setprop` works live mid-stream for instant A/B comparison. Setting it to `false` *before* launching WiVRn prevents swapchain allocation entirely (zero VRAM overhead).

Stand in a static scene with clear foreground/midground geometry at ~2 m (e.g., SteamVR Home or a dark-grid test scene) and strafe left/right (`±X`), crouch/stand (`±Y`), and lean forward/backward (`±Z`) while running:

| Step | Command | Expected Visual Behavior |
|---|---|---|
| **1. Baseline (canonical `cur_ndc - prev_ndc`)** | `adb shell setprop debug.wivrn.spacewarp_mv_flip 0`<br>`adb shell setprop debug.wivrn.spacewarp_const_depth_m 2.0`<br>`adb shell setprop debug.wivrn.spacewarp_debug_force_skip false` | Objects near `2.0 m` glide smoothly during lateral/vertical/forward translation with **no** double-vision or backward judder. |
| **2. Verify AppSW is actually active (Force Skip A/B)** | `adb shell setprop debug.wivrn.spacewarp_debug_force_skip true`<br>*(then back to `false`)* | With `true`, translation reverts to 45 Hz ATW double-image judder; with `false`, translation smooths out immediately. |
| **3. Verify Zero-MV sanity check** | `adb shell setprop debug.wivrn.spacewarp_mv_flip 32` | Synthesized frames freeze motion (reverts to ATW-like judder on translation). Confirms MV swapchain data is actively consumed by Meta compositor. |
| **4. Check X/Y/Z sign conventions (only if Step 1 doubles judder!)** | Test bitmask values:<br>- `1` = negate X<br>- `2` = negate Y (checks Vulkan Y-down vs OpenGL Y-up)<br>- `4` = negate Z<br>- `7` = negate X, Y, Z (switches to `prev_ndc - cur_ndc`)<br>- `8` = scale XY by `0.5` (`[-1, 1]` UV-space instead of `[-2, 2]` NDC-space)<br>- `16` = scale Z by `2.0` (`[-2, 2]` instead of `[-1, 1]`) | The winning bitmask makes objects at `spacewarp_const_depth_m` rock-solid during strafing (`X`), crouching (`Y`), and leaning (`Z`). Record the winning value so defaults can be locked before Stage 2! |
| **5. Distance Plane Sanity Check** | `adb shell setprop debug.wivrn.spacewarp_const_depth_m 1.0` vs `5.0` | Setting `1.0` locks ~1 m objects and over-warps distant walls; setting `5.0` locks ~5 m walls and under-warps near objects. |
| **6. Lifecycle & Edge-Case Stress Checks** | - Open & close the WiVRn in-stream GUI (`stream_tab::settings` / `stats`)<br>- Trigger Quest recenter (hold Meta button)<br>- Toggle Application SpaceWarp OFF (`fps_divider=1`) and back ON (`fps_divider=2`) live<br>- Suspend/resume headset (>3 s unfocused) | Clean transitions with zero crashes, zero stuck swapchains, zero black frames, and clean `FRAME_SKIP_BIT` recovery on first frame after each discontinuity. |
| **7. Reset Debug Properties After Testing** | `adb shell setprop debug.wivrn.spacewarp_mv_flip 0`<br>`adb shell setprop debug.wivrn.spacewarp_const_depth_m 2.0`<br>`adb shell setprop debug.wivrn.spacewarp_debug_force_skip false`<br>`adb shell setprop debug.wivrn.spacewarp_enabled true` | Restores clean defaults. |

### 5.3 Vulkan Validation Layer Check

Run once with the validation-layer APK (`./gradlew assembleDebugWithValidationLayer --offline`) while `fps_divider == 2` and verify **zero** `VUID-*` errors covering:
- `VkRenderPass` attachment layouts (`eColorAttachmentOptimal` / `eDepthStencilAttachmentOptimal`) and subpass dependencies;
- `VkImageView` aspect masks (especially if a packed depth-stencil format such as `D24_UNORM_S8_UINT` is selected);
- `xrAcquireSwapchainImage` / `xrWaitSwapchainImage` / `xrReleaseSwapchainImage` ordering across both MV and Depth swapchains;
- `XrCompositionLayerProjectionView::next` chain containing `XrCompositionLayerSpaceWarpInfoFB` (and `XrCompositionLayerDepthInfoKHR` when present).
