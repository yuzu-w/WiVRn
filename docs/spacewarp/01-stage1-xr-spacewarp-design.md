# Stage 1 Engineering Blueprint: Client `XR_FB_space_warp` Pipeline

> **Target**: WiVRn Client (`client/`) — Stage 1 of [`docs/PLAN-spacewarp.md`](../PLAN-spacewarp.md)  
> **Baseline**: Post-Stage-0 working tree (`client/scenes/stream.{h,cpp}` with `sync_fps_divider()`, `active_fps_divider`, and `late_frame_selection` / `late_latch` half-FPS fixes verified in [`00-stage0-half-fps.md`](./00-stage0-half-fps.md))  
> **Compiler Constraint**: `WIVRN_WERROR=ON` across all targets (Linux desktop client + Android `arm64-v8a` Debug & RelWithDebInfo, per [`ENV-and-build-guide.md`](./ENV-and-build-guide.md))  
> **Downstream Alignment**: Stage 2 interface contract aligned directly with [`02-stage2-server-protocol-design.md`](./02-stage2-server-protocol-design.md) (§4.2, §6.1–6.3)

---

## 1. OpenXR Header & Specification Verification

### 1.1 Verified Headers in Workspace

Both the bundled Android OpenXR SDK header and the host Linux system OpenXR header were directly inspected:

| Target | Header Path | `XR_CURRENT_API_VERSION` | Source in CMake |
|---|---|---|---|
| **Android client (`arm64-v8a`)** | `.cxx/RelWithDebInfo/4u1im2a3/arm64-v8a/_deps/openxr_loader-src/include/openxr/openxr.h` (identical across all `.cxx/` build dirs) | `XR_MAKE_VERSION(1, 1, 59)` (line 29) | `CMakeLists.txt:258` (`OpenXR-SDK release-1.1.59`) |
| **Linux desktop client** | `/usr/include/openxr/openxr.h` | `XR_MAKE_VERSION(1, 1, 60)` (line 29) | `CMakeLists.txt:220` (`find_package(OpenXR 1.1.59 REQUIRED)`) |

### 1.2 Verified `XR_FB_space_warp` Tokens & Structs

Exact definitions verified in `.cxx/RelWithDebInfo/4u1im2a3/arm64-v8a/_deps/openxr_loader-src/include/openxr/openxr.h` (and matching `/usr/include/openxr/openxr.h` +3 lines):

- **Extension macro & version** (lines 6019–6021):
  - `#define XR_FB_space_warp 1`
  - `#define XR_FB_space_warp_SPEC_VERSION 2`
  - `#define XR_FB_SPACE_WARP_EXTENSION_NAME "XR_FB_space_warp"`
- **`XrStructureType` enum values** (lines 596–597):
  - `XR_TYPE_COMPOSITION_LAYER_SPACE_WARP_INFO_FB = 1000171000`
  - `XR_TYPE_SYSTEM_SPACE_WARP_PROPERTIES_FB = 1000171001`
- **Flag type & bit** (lines 6022–6025):
  - `typedef XrFlags64 XrCompositionLayerSpaceWarpInfoFlagsFB;`
  - `static const XrCompositionLayerSpaceWarpInfoFlagsFB XR_COMPOSITION_LAYER_SPACE_WARP_INFO_FRAME_SKIP_BIT_FB = 0x00000001;`
- **`XrSystemSpaceWarpPropertiesFB`** (lines 6042–6047, extends `XrSystemProperties`):
  ```c
  typedef struct XrSystemSpaceWarpPropertiesFB {
      XrStructureType       type;
      void* XR_MAY_ALIAS    next;
      uint32_t              recommendedMotionVectorImageRectWidth;
      uint32_t              recommendedMotionVectorImageRectHeight;
  } XrSystemSpaceWarpPropertiesFB;
  ```
- **`XrCompositionLayerSpaceWarpInfoFB`** (lines 6028–6039, extends `XrCompositionLayerProjectionView`):
  ```c
  typedef struct XrCompositionLayerSpaceWarpInfoFB {
      XrStructureType                           type;
      const void* XR_MAY_ALIAS                  next;
      XrCompositionLayerSpaceWarpInfoFlagsFB    layerFlags;
      XrSwapchainSubImage                       motionVectorSubImage;
      XrPosef                                   appSpaceDeltaPose;
      XrSwapchainSubImage                       depthSubImage;
      float                                     minDepth;
      float                                     maxDepth;
      float                                     nearZ;
      float                                     farZ;
  } XrCompositionLayerSpaceWarpInfoFB;
  ```

> **Critical Spec Subtlety #1 — No `supportsSpaceWarp` Boolean:**  
> Unlike `XrSystemHandTrackingPropertiesEXT` or `XrSystemFoveationEyeTrackedPropertiesMETA`, `XrSystemSpaceWarpPropertiesFB` has **no** `XrBool32 supportsSpaceWarp` member. Runtime capability MUST be verified by:
> 1. `inst.has_extension(XR_FB_SPACE_WARP_EXTENSION_NAME)` is `true`;
> 2. `recommendedMotionVectorImageRectWidth > 0 && recommendedMotionVectorImageRectHeight > 0` (and clamped/validated against `XrSystemProperties::graphicsProperties.maxSwapchainImageWidth/Height`);
> 3. `xrEnumerateSwapchainFormats` includes `VK_FORMAT_R16G16B16A16_SFLOAT` AND at least one supported depth format (see §3.1).
>
> **Critical Spec Subtlety #2 — OpenXR 1.1 `version_info` Compatibility:**  
> Verified in `client/xr/instance.cpp:68–91`: `XR_FB_space_warp` is neither promoted into nor removed from OpenXR 1.1 (`version_info::versions`), so `create_instance()` will request it cleanly on both OpenXR 1.1 and OpenXR 1.0 runtimes.

### 1.3 Verified `XR_EXT_frame_synthesis` Availability (Future Path)

`XR_EXT_frame_synthesis` **is also present** in both bundled and system headers (Android header lines 622–623 and 6592–6624):
- `XR_EXT_frame_synthesis_SPEC_VERSION = 1`, `XR_EXT_FRAME_SYNTHESIS_EXTENSION_NAME = "XR_EXT_frame_synthesis"`
- `XR_TYPE_FRAME_SYNTHESIS_INFO_EXT = 1000211000`, `XR_TYPE_FRAME_SYNTHESIS_CONFIG_VIEW_EXT = 1000211001`
- `XrFrameSynthesisInfoEXT` adds `motionVectorScale` (`XrVector4f`), `motionVectorOffset` (`XrVector4f`), and flags `XR_FRAME_SYNTHESIS_INFO_USE_2D_MOTION_VECTOR_BIT_EXT` (`0x1`) and `XR_FRAME_SYNTHESIS_INFO_REQUEST_RELAXED_FRAME_INTERVAL_BIT_EXT` (`0x2`). Resolution is queried via `XrFrameSynthesisConfigViewEXT` chained on `XrViewConfigurationView`.

**Stage 1 Decision**: Implement `XR_FB_space_warp` first (shipped on Meta Quest 3 and PICO 4 / 4 Ultra today). Keep the Vulkan MV + Depth synthesis pass (`stream_spacewarp`) decoupled from the OpenXR struct packing so an `XR_EXT_frame_synthesis` submission path can later reuse the exact same swapchains, RenderPass, and GLSL shaders with zero shader changes.

---

## 2. File-by-File Change Specification

All files below have been audited against the actual repository. Note that `client/xr/swapchain.{h,cpp}` and `client/CMakeLists.txt` require **zero modifications** (explained below).

| File | Action | Purpose |
|---|---|---|
| `client/application.cpp` | Edit | Add `XR_FB_SPACE_WARP_EXTENSION_NAME` to `opt_extensions`; log SpaceWarp support & recommended extent at startup |
| `client/xr/system.h`, `client/xr/system.cpp` | Edit | Query & cache `XrSystemSpaceWarpPropertiesFB`; expose `space_warp_supported()`, `space_warp_properties()`, `space_warp_recommended_extent()` |
| `client/xr/swapchain.h`, `client/xr/swapchain.cpp` | **No change** | Already sets `SAMPLED_BIT \| COLOR_ATTACHMENT_BIT` for `eR16G16B16A16Sfloat` and `SAMPLED_BIT \| DEPTH_STENCIL_ATTACHMENT_BIT` for all depth formats (`swapchain.cpp:46–59`), supports `array_size = 2`, `foveation = false`, `transfer_dst = false` |
| `client/scene.h`, `client/scene.cpp` | Edit | Add `space_warp_views` to `scene::layer`, add `set_space_warp(...)`, and chain `color.next` in `scene::render_end()` without clobbering `depth_views` |
| `client/utils/env.h` | Edit | Add `env<float>` specialization (required by `boost::pfr` loop in `hmd_traits.cpp:311` for float calibration traits) |
| `client/hmd_traits.h`, `client/hmd_traits.cpp` | Edit | Add runtime-overridable SpaceWarp control & calibration traits (`debug.wivrn.spacewarp_*` / `WIVRN_SPACEWARP_*`) |
| `client/scenes/stream_spacewarp.h`, `client/scenes/stream_spacewarp.cpp` | **Create** | Encapsulate MV & Depth swapchains, Vulkan RenderPass/Pipeline/Framebuffer cache, 3D camera MV math, live sysprop calibration reload, `FRAME_SKIP_BIT` history tracker, and Stage 2 depth-input hook |
| `client/shaders/spacewarp.glsl` | **Create** | Fullscreen-triangle GLSL 450 vertex + fragment shader (Stage 1 constant depth + 3D camera MV); auto-discovered by `client/CMakeLists.txt:156` (`file(GLOB_RECURSE ... "*.glsl")`) |
| `client/scenes/stream.h`, `client/scenes/stream.cpp` | Edit | Own `std::optional<stream_spacewarp> spacewarp;`, drive lifecycle from `sync_fps_divider()` / `ensure_spacewarp()` / `on_xr_event()` / `on_unfocused()`, record MV+Depth pass into existing `command_buffer`, submit `set_space_warp(...)` |
| `client/CMakeLists.txt` | **No change** | Uses `file(GLOB LOCAL_SOURCE CONFIGURE_DEPENDS "scenes/*.cpp" ...)` (line 146) and `file(GLOB_RECURSE VULKAN_SHADERS CONFIGURE_DEPENDS "*.glsl")` (line 156); new `.cpp` and `.glsl` files are picked up automatically on reconfigure/build |

### 2.1 `client/application.cpp`

1. In `application::initialize()` (`opt_extensions`, around lines 1405–1411, alphabetical):
   ```cpp
   XR_FB_SCENE_EXTENSION_NAME,
   XR_FB_SPACE_WARP_EXTENSION_NAME,
   XR_FB_SPATIAL_ENTITY_EXTENSION_NAME,
   ```
   Because `application.cpp:1435–1442` automatically intersects `opt_extensions` against `xr::instance::extensions()` and checks `runtime_hmd_traits.blacklisted_extensions`, users can also blacklist the extension at runtime via `adb shell setprop debug.wivrn.blacklisted_extensions XR_FB_space_warp`.
2. In `application::initialize()` logging section (around line 1492, right after `openxr_post_processing_supported`):
   ```cpp
   if (xr_system_id.space_warp_supported())
   {
       const auto sw_extent = xr_system_id.space_warp_recommended_extent();
       spdlog::info("    SpaceWarp (XR_FB_space_warp) support: true (recommended {}x{})",
                    sw_extent.width,
                    sw_extent.height);
   }
   else
   {
       spdlog::info("    SpaceWarp (XR_FB_space_warp) support: false");
   }
   ```

### 2.2 `client/xr/system.h` & `client/xr/system.cpp`

**`client/xr/system.h` additions inside `class system`:**
```cpp
// Private members (alongside hand_tracking_supported_, keyboard_tracking_supported_):
bool space_warp_supported_ = false;
XrSystemSpaceWarpPropertiesFB space_warp_properties_{
        .type = XR_TYPE_SYSTEM_SPACE_WARP_PROPERTIES_FB,
};

// Public methods:
XrSystemSpaceWarpPropertiesFB space_warp_properties() const;
bool space_warp_supported() const;
XrExtent2Di space_warp_recommended_extent() const;
```

**`client/xr/system.cpp` implementation:**
- In `xr::system::system(xr::instance & inst, XrFormFactor formfactor)` (right after `keyboard_tracking_supported_`, line 76):
  ```cpp
  if (inst.has_extension(XR_FB_SPACE_WARP_EXTENSION_NAME))
  {
      XrSystemSpaceWarpPropertiesFB sw_prop{
              .type = XR_TYPE_SYSTEM_SPACE_WARP_PROPERTIES_FB,
      };
      XrSystemProperties prop{
              .type = XR_TYPE_SYSTEM_PROPERTIES,
              .next = &sw_prop,
      };
      CHECK_XR(xrGetSystemProperties(inst, id, &prop));

      if (prop.graphicsProperties.maxSwapchainImageWidth > 0)
          sw_prop.recommendedMotionVectorImageRectWidth = std::min(
                  sw_prop.recommendedMotionVectorImageRectWidth,
                  prop.graphicsProperties.maxSwapchainImageWidth);
      if (prop.graphicsProperties.maxSwapchainImageHeight > 0)
          sw_prop.recommendedMotionVectorImageRectHeight = std::min(
                  sw_prop.recommendedMotionVectorImageRectHeight,
                  prop.graphicsProperties.maxSwapchainImageHeight);

      space_warp_properties_ = sw_prop;
      space_warp_supported_ =
              sw_prop.recommendedMotionVectorImageRectWidth > 0 and
              sw_prop.recommendedMotionVectorImageRectHeight > 0;
  }
  ```
  *Note*: Guarding the `xrGetSystemProperties` query with `inst.has_extension(XR_FB_SPACE_WARP_EXTENSION_NAME)` avoids OpenXR core validation errors (`XR_ERROR_VALIDATION_FAILURE`) on runtimes that do not enable `XR_FB_space_warp`.
- Accessors:
  ```cpp
  XrSystemSpaceWarpPropertiesFB xr::system::space_warp_properties() const
  {
      return space_warp_properties_;
  }

  bool xr::system::space_warp_supported() const
  {
      return space_warp_supported_;
  }

  XrExtent2Di xr::system::space_warp_recommended_extent() const
  {
      return {
              static_cast<int32_t>(space_warp_properties_.recommendedMotionVectorImageRectWidth),
              static_cast<int32_t>(space_warp_properties_.recommendedMotionVectorImageRectHeight),
      };
  }
  ```

### 2.3 `client/scene.h` & `client/scene.cpp` (Safe `next`-Chain Linking)

**`client/scene.h` additions:**
- Inside `struct scene::layer` (line 142, immediately after `depth_views`):
  ```cpp
  beman::inplace_vector::inplace_vector<XrCompositionLayerProjectionView, max_views> color_views;       // Used by XrCompositionLayerProjection
  beman::inplace_vector::inplace_vector<XrCompositionLayerDepthInfoKHR, max_views> depth_views;         // Used by XrCompositionLayerProjection
  beman::inplace_vector::inplace_vector<XrCompositionLayerSpaceWarpInfoFB, max_views> space_warp_views; // Used by XrCompositionLayerProjection
  ```
- Protected helper method (line 199, right alongside `set_layer_settings`):
  ```cpp
  void set_space_warp(std::span<const XrCompositionLayerSpaceWarpInfoFB> space_warp_views);
  ```

**Why `set_space_warp(...)` instead of changing `add_projection_layer(...)`:**
- Zero churn to existing callers (`scene::render_world`, foveation dummy layer in `stream.cpp`, lobby).
- Matches WiVRn's exact fluent layer-modifier pattern (`set_color_scale_bias`, `set_depth_test`, `set_layer_settings`).
- Stores `XrCompositionLayerSpaceWarpInfoFB` **by value** inside `scene::layer` (no dangling pointers even if `std::vector<layer> layers` reallocates when `draw_gui()` pushes additional layers before `render_end()`).

**`client/scene.cpp` additions:**
1. Implement `scene::set_space_warp`:
   ```cpp
   void scene::set_space_warp(std::span<const XrCompositionLayerSpaceWarpInfoFB> space_warp_views)
   {
       assert(not layers.empty());
       assert(std::holds_alternative<XrCompositionLayerProjection>(layers.back().composition_layer));
       assert(space_warp_views.size() == layers.back().color_views.size());
       layers.back().space_warp_views.assign(space_warp_views.begin(), space_warp_views.end());
   }
   ```
2. Update `scene::render_end()` (`client/scene.cpp:414–421`) so `depth_views` and `space_warp_views` both prepend to `color.next` without overwriting each other (exact same singly-linked list prepend pattern used on lines 431–448 for `color_scale_bias`, `depth_test`, and `settings`):
   ```cpp
   [&](XrCompositionLayerProjection & layer) {
       layer.views = i.color_views.data();

       for (auto & color: i.color_views)
           color.next = nullptr;

       for (auto [color, depth]: std::views::zip(i.color_views, i.depth_views))
       {
           depth.type = XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR;
           depth.next = color.next;
           color.next = &depth;
       }

       for (auto [color, space_warp]: std::views::zip(i.color_views, i.space_warp_views))
       {
           space_warp.type = XR_TYPE_COMPOSITION_LAYER_SPACE_WARP_INFO_FB;
           space_warp.next = color.next;
           color.next = &space_warp;
       }

       return reinterpret_cast<XrCompositionLayerBaseHeader *>(&layer);
   },
   ```
   - When only `depth_views` is populated (`render_world`): `color.next → &depth → nullptr`.
   - When only `space_warp_views` is populated (`stream`): `color.next → &space_warp → nullptr`.
   - When both are populated: `color.next → &space_warp → &depth → nullptr`.

### 2.4 `client/utils/env.h` & `client/hmd_traits.{h,cpp}` (Calibration & Debug Toggles)

`hmd_traits::init()` (`client/hmd_traits.cpp:311–388`) uses `boost::pfr::for_each_field_with_name` to auto-bind every member field to:
- Android: `adb shell setprop debug.wivrn.<field_name> <value>`
- Linux: `export WIVRN_<FIELD_NAME>=<value>`

Because `client/utils/env.h` currently specializes `std::string`, `uint32_t`, `bool`, `unordered_map`, `unordered_set`, and `std::vector<float>` — **but NOT scalar `float`** — adding float traits requires adding `env<float>` to `client/utils/env.h`:

```cpp
template <>
inline std::optional<float> env(std::string_view name)
{
	const auto value = env<std::string>(name);
	if (not value)
		return std::nullopt;
	try
	{
		const float parsed = std::stof(*value);
		if (not std::isfinite(parsed))
			return std::nullopt;
		return parsed;
	}
	catch (std::exception & e)
	{
		spdlog::warn("failed to parse {} (value: {}): {}", name, *value, e.what());
		return std::nullopt;
	}
}
```
*(Include `<cmath>` in `client/utils/env.h`.)*

**New fields in `client/hmd_traits.h`** (grouped under `// Application SpaceWarp (XR_FB_space_warp)` right after `boost_thread_priority`):
```cpp
// Application SpaceWarp (XR_FB_space_warp)
bool spacewarp_enabled = true;           // Master kill-switch (active only when fps_divider > 1 and runtime supports XR_FB_space_warp)
uint32_t spacewarp_mv_flip = 0;          // Calibration bitmask: 1=negX, 2=negY, 4=negZ, 8=xy*0.5, 16=z*2.0, 32=zeroMV
float spacewarp_const_depth_m = 2.0f;    // Stage 1 constant plane distance in meters
float spacewarp_near_z = 0.05f;          // Stage 1 depth projection near plane (m)
float spacewarp_far_z = 1000.0f;         // Stage 1 depth projection far plane (m)
bool spacewarp_allow_cropped_fov = false;// Disabled by default in Stage 1 per PLAN-spacewarp §3.3
bool spacewarp_debug_force_skip = false; // Force XR_COMPOSITION_LAYER_SPACE_WARP_INFO_FRAME_SKIP_BIT_FB every frame
```

**Live Hot-Reload on Quest 3 (No Restart Needed During Calibration):**  
Since `hmd_traits::init()` runs only once at process startup, `stream_spacewarp::poll_live_properties()` (public method, called unconditionally once per rendered frame whenever `spacewarp.has_value()` **before** evaluating `submit_spacewarp`) polls `env<uint32_t>("spacewarp_mv_flip")`, `env<float>("spacewarp_const_depth_m")`, `env<bool>("spacewarp_debug_force_skip")`, and `env<bool>("spacewarp_enabled")` once every 45 rendered frames (~1 Hz at 45 fps, `< 2 µs` via Android `__system_property_find` shared memory) on `#ifdef __ANDROID__`, logging any live change. Polling unconditionally before the `live_enabled()` check prevents `spacewarp_enabled = 0` from latching off forever (toggling `0 → 1` always resumes cleanly) and lets an engineer wearing Quest 3 iterate `adb shell setprop debug.wivrn.spacewarp_mv_flip <mask>` in real time without restarting WiVRn or reconnecting the PC stream.

---

## 3. Swapchain & Vulkan Graphics RenderPass Architecture

### 3.1 Swapchain Format Negotiation & Usage Flags

Unlike `scene::depth_format` (`client/scene.cpp:77–85`, which only checks `physical_device.getImageFormatProperties`), OpenXR requires swapchain formats to be enumerated by **`session.get_swapchain_formats()` (`xrEnumerateSwapchainFormats`)** AND supported as Vulkan optimal-tiling attachments.

Inside `stream_spacewarp::select_formats(xr::session &, vk::raii::PhysicalDevice &)`:

1. Query `const auto xr_formats = session.get_swapchain_formats();`
2. **Motion Vector Format**:
   - Require `vk::Format::eR16G16B16A16Sfloat` present in `xr_formats` AND `(physical_device.getFormatProperties(fmt).optimalTilingFeatures & vk::FormatFeatureFlagBits::eColorAttachment)`.
   - Do **not** fall back to `R16G16Sfloat` for `XR_FB_space_warp` (3D motion vectors require 3+ channels; Meta's runtime expects `RGBA16F`). If unavailable, log an error and cleanly disable SpaceWarp.
3. **Depth Format** (first match in priority order present in `xr_formats` AND supporting `vk::FormatFeatureFlagBits::eDepthStencilAttachment`):
   1. `vk::Format::eD32Sfloat` — **preferred**: 32-bit float mantissa gives `< 0.5 mm` error at 10 m and `< 1.2 cm` at 50 m under Standard-Z `[0.05, 1000]`, single depth aspect (no wasted stencil byte).
   2. `vk::Format::eD24UnormS8Uint` — standard Adreno / Meta Quest depth-stencil format (24-bit depth; requires `eDepth | eStencil` aspectMask on attachment `VkImageView`, see §3.3).
   3. `vk::Format::eX8D24UnormPack32` — 24-bit depth without stencil aspect.
   4. `vk::Format::eD32SfloatS8Uint` — 32-bit float + stencil (`eDepth | eStencil` aspectMask).
   5. `vk::Format::eD16Unorm` — last-resort fallback; if selected, log a warning and clamp effective `far_z` to `min(far_z, 100.0f)` to avoid exhausting 16-bit Standard-Z precision beyond 5 m.
4. Log all candidate formats found in `xr_formats` and the selected `(mv_format, depth_format)` pair at `spdlog::info` level (directly feeds [`PLAN-spacewarp.md`](../PLAN-spacewarp.md) §6.2 hardware bringup log).
5. **Swapchain Creation** (reusing existing `xr::swapchain` constructor unchanged):
   ```cpp
   mv_swapchain = xr::swapchain(
           instance, session, device,
           mv_format, extent.width, extent.height,
           /*sample_count=*/1, /*array_size=*/2,
           /*foveation=*/false, /*transfer_dst=*/false);

   depth_swapchain = xr::swapchain(
           instance, session, device,
           depth_format, extent.width, extent.height,
           /*sample_count=*/1, /*array_size=*/2,
           /*foveation=*/false, /*transfer_dst=*/false);
   ```
   - `mv_swapchain` usage flags: `XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT`.
   - `depth_swapchain` usage flags: `XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT`.
   - **No `TRANSFER_DST_BIT`, no `UNORDERED_ACCESS_BIT`, no `foveation` FDM**: strictly complies with Meta Quest 3 and PICO 4 runtime restrictions (`PLAN-spacewarp.md` §5).

### 3.2 Why a Single Combined Graphics RenderPass (Per-Eye Fullscreen Triangle)

| Alternative | Verdict | Reason |
|---|---|---|
| Compute shader + `STORAGE_BIT` / `TRANSFER_DST_BIT` | **Rejected** | Quest 3 OpenXR runtime may reject `STORAGE`/`TRANSFER_DST` on SpaceWarp MV & Depth swapchains; depth formats cannot be storage-image written in Vulkan |
| Two separate passes (MV pass + Depth pass) | **Rejected** | Doubles tile binning overhead on Adreno TBDR and reads Stage 2 depth texture twice |
| Multiview (`viewMask = 0b11`) + UBO | **Deferred / Not preferred** | Exceeds 128 B push constants (needs 192 B UBO), and mobile Adreno drivers historically have more quirks combining `VK_KHR_multiview` + `gl_FragDepth` on external OpenXR depth swapchains |
| **Single combined Graphics RenderPass (Color = MV, Depth = Depth), looped per eye (`view = 0, 1`), fullscreen triangle, 128 B push constants** | **Selected** | Guaranteed usage compatibility; zero UBO & zero descriptor pool in Stage 1; matches `stream_defoveator.cpp` idiom; 100% pixels written with zero overdraw (`~0.08–0.15 ms` total for both `~384×384` eyes on Adreno 740) |

### 3.3 Exact Vulkan `VkRenderPass`, `VkImageView`, `VkFramebuffer`, & `VkPipeline` Specification

#### A. `VkRenderPass` (2 attachments, 1 subpass)
- **Attachment 0 — Motion Vector Color Attachment**:
  - `format = mv_format` (`eR16G16B16A16Sfloat`), `samples = e1`
  - `loadOp = eDontCare`, `storeOp = eStore` (fullscreen triangle overwrites every pixel → zero Adreno GMEM tile-load traffic!)
  - `stencilLoadOp = eDontCare`, `stencilStoreOp = eDontCare`
  - `initialLayout = eUndefined`, `finalLayout = eColorAttachmentOptimal` (OpenXR Vulkan release layout for `COLOR_ATTACHMENT_BIT`, matching `stream_defoveator.cpp:210`)
- **Attachment 1 — Depth Attachment**:
  - `format = depth_format`, `samples = e1`
  - `loadOp = eDontCare`, `storeOp = eStore` (unconditional overwrite via `COMPARE_OP_ALWAYS`)
  - `stencilLoadOp = eDontCare`, `stencilStoreOp = eDontCare`
  - `initialLayout = eUndefined`, `finalLayout = eDepthStencilAttachmentOptimal` (OpenXR Vulkan release layout for `DEPTH_STENCIL_ATTACHMENT_BIT`, matching `scene_renderer.cpp:373`)
- **Subpass 0**:
  - `pipelineBindPoint = eGraphics`
  - `colorAttachmentCount = 1` (`{attachment = 0, layout = eColorAttachmentOptimal}`)
  - `pDepthStencilAttachment = {attachment = 1, layout = eDepthStencilAttachmentOptimal}`
- **Subpass Dependencies** (ensuring clean layout transitions and memory visibility before OpenXR compositor consumption):
  - `EXTERNAL → 0`:
    - `srcStageMask = eColorAttachmentOutput | eEarlyFragmentTests | eLateFragmentTests`
    - `dstStageMask = eColorAttachmentOutput | eEarlyFragmentTests | eLateFragmentTests`
    - `srcAccessMask = {}`
    - `dstAccessMask = eColorAttachmentWrite | eDepthStencilAttachmentWrite`
  - `0 → EXTERNAL`:
    - `srcStageMask = eColorAttachmentOutput | eEarlyFragmentTests | eLateFragmentTests`
    - `dstStageMask = eBottomOfPipe`
    - `srcAccessMask = eColorAttachmentWrite | eDepthStencilAttachmentWrite`
    - `dstAccessMask = {}`

#### B. `VkImageView` & Depth-Stencil Aspect Rule
- **MV ImageViews**: For each `img_idx` in `[0 .. mv_images.size())` and each `view` in `{0, 1}`:
  - `viewType = e2D`, `format = mv_format`, `aspectMask = eColor`, `baseArrayLayer = view`, `layerCount = 1`.
- **Depth ImageViews**: For each `img_idx` in `[0 .. depth_images.size())` and each `view` in `{0, 1}`:
  - **CRITICAL Vulkan Validation Rule**: For packed depth-stencil formats (`eD24UnormS8Uint`, `eD32SfloatS8Uint`, `eD16UnormS8Uint`), the framebuffer attachment `VkImageView` MUST include **both** `eDepth | eStencil` in `aspectMask`! For depth-only formats (`eD32Sfloat`, `eX8D24UnormPack32`, `eD16Unorm`), `aspectMask = eDepth` ONLY.
  ```cpp
  static vk::ImageAspectFlags depth_attachment_aspect(vk::Format format)
  {
      switch (format)
      {
          case vk::Format::eD16UnormS8Uint:
          case vk::Format::eD24UnormS8Uint:
          case vk::Format::eD32SfloatS8Uint:
              return vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil;
          default:
              return vk::ImageAspectFlagBits::eDepth;
      }
  }
  ```

#### C. `VkFramebuffer` Pairing Cache (`mv_idx` × `depth_idx`)
- **CRITICAL OpenXR Invariant**: OpenXR does **not** guarantee `mv_swapchain.acquire() == depth_swapchain.acquire()`, nor that `mv_swapchain.images().size() == depth_swapchain.images().size()`.
- Store `std::vector<vk::raii::Framebuffer> framebuffers;` sized `mv_count * depth_count * 2` (initially `nullptr`, lazily created on first `(mv_idx, depth_idx, view)` tuple):
  - `index = (mv_idx * depth_count + depth_idx) * 2 + view`
  - `attachments = { mv_image_views[mv_idx * 2 + view], depth_image_views[depth_idx * 2 + view] }`
  - `width = extent.width`, `height = extent.height`, `layers = 1`.
  - At typical 3-image swapchains, at most 3–9 tiny framebuffers are ever allocated.

#### D. `VkPipeline` & `gl_FragDepth` vs Fixed-Function Depth on Quest 3 (Adreno 740)
- **Can Quest 3 / Adreno 740 write depth via `gl_FragDepth`?**  
  **Yes** — `gl_FragDepth` (SPIR-V `DepthReplacing`) is core Vulkan 1.0 and fully supported on Adreno 740. On mobile TBDR GPUs, `gl_FragDepth` disables Early-Z/LRZ rejection and can disable depth compression, **but** our SpaceWarp pass draws only **one** fullscreen triangle (`0%` overdraw, `~384×384` stereo), so Early-Z provides zero benefit anyway.
- **Even better — Split Stage 1 and Stage 2 cleanly**:
  - **Stage 1 (`spacewarp.glsl`)**: Constant depth is uniform across the entire triangle! The vertex shader sets `gl_Position = vec4(uv * 2.0 - 1.0, pc.mv_scale.w, 1.0)` directly (`pc.mv_scale.w = const_ndc_z`). The fragment shader **does NOT touch `gl_FragDepth`**, so fixed-function rasterization writes the depth attachment with full Adreno UBWC depth compression!
  - **Stage 2 (`spacewarp_depth.frag.glsl`)**: Uses the exact same `spacewarp.vert` (with `gl_Position.z = 0.0`), samples the uploaded `R16_UNORM` 2-layer depth texture, computes 3D Camera MV, and writes `gl_FragDepth = z_ndc_cur` in the exact same single RenderPass!
- **CRITICAL Vulkan `VkPipelineDepthStencilStateCreateInfo` Requirement**:
  ```cpp
  .DepthStencilState = {{
      .depthTestEnable = VK_TRUE,                // MUST be TRUE! Vulkan ignores depthWriteEnable when depthTestEnable == FALSE
      .depthWriteEnable = VK_TRUE,
      .depthCompareOp = vk::CompareOp::eAlways,  // Unconditionally overwrite every pixel's depth
      .depthBoundsTestEnable = VK_FALSE,
      .stencilTestEnable = VK_FALSE,
  }},
  ```
- **Other Pipeline States**:
  - `VertexBindingDescriptions = {}`, `VertexAttributeDescriptions = {}` (vertex-less fullscreen triangle via `gl_VertexIndex`: `cmd.draw(3, 1, 0, 0)`).
  - `InputAssemblyState = { .topology = vk::PrimitiveTopology::eTriangleList }`.
  - `RasterizationState = { .polygonMode = vk::PolygonMode::eFill, .cullMode = vk::CullModeFlagBits::eNone, .lineWidth = 1.0f }`.
  - `MultisampleState = { .rasterizationSamples = vk::SampleCountFlagBits::e1 }`.
  - `ColorBlendAttachments = {{ .blendEnable = VK_FALSE, .colorWriteMask = eR | eG | eB | eA }}`.
  - `Viewport` & `Scissor`: `{0, 0, width, height}` with `minDepth = 0.0f, maxDepth = 1.0f` (static or dynamic).
  - `PipelineLayout`:
    - Stage 1: `setLayoutCount = 0`, `pushConstantRangeCount = 1` (`stageFlags = eVertex | eFragment`, `offset = 0`, `size = 128`).
    - Stage 2: adds 1 `VK_KHR_push_descriptor` set layout (`binding 0 = eCombinedImageSampler` in `eFragment`, already unconditionally enabled at `client/application.cpp:896`).

#### E. Member Destruction Order (Zero Validation Errors on Teardown)
C++ destroys members in reverse order of declaration. Declare members in `class stream_spacewarp` in this exact order:
1. `vk::raii::Device & device;`
2. `xr::swapchain mv_swapchain;`
3. `xr::swapchain depth_swapchain;`
4. `vk::raii::RenderPass renderpass = nullptr;`
5. `vk::raii::PipelineLayout pipeline_layout = nullptr;`
6. `vk::raii::Pipeline pipeline_const = nullptr;`
7. `std::vector<vk::raii::ImageView> mv_image_views;`
8. `std::vector<vk::raii::ImageView> depth_image_views;`
9. `std::vector<vk::raii::Framebuffer> framebuffers;`

And in `~stream_spacewarp()`, call `device.waitIdle();` before member destruction begins so in-flight GPU work finishes before any framebuffer, image view, or OpenXR swapchain is destroyed.

---

## 4. Exact 3D Camera Motion Vector Math & Convention Verification

### 4.1 Critical Discrepancy vs `docs/PLAN-spacewarp.md` §3.2(4)

> **IMPORTANT CORRECTION**:  
> `docs/PLAN-spacewarp.md` §3.2(4) tentatively described AppSW MV as "`prev - cur`".  
> Verification against **Meta's Official Application SpaceWarp OpenXR Guide** and shipping Vulkan OpenXR implementations (**Godot 4 `XR_FB_space_warp`**, **Unity Meta OpenXR `OculusMotionVectorCore.hlsl`**) confirms the official `XR_FB_space_warp` formula is:
> $$\vec{v}_{\text{AppSW}} = \text{NDC}_{\text{cur}} - \text{NDC}_{\text{prev}}, \qquad \text{outMotionVector} = \begin{pmatrix}\text{NDC}_{\text{cur}}.x - \text{NDC}_{\text{prev}}.x \\ \text{NDC}_{\text{cur}}.y - \text{NDC}_{\text{prev}}.y \\ \text{NDC}_{\text{cur}}.z - \text{NDC}_{\text{prev}}.z \\ 0.0\end{pmatrix}$$
> i.e., **forward velocity in NDC space** (from previous frame $t-1$ to current frame $t$, range $[-2, +2]$ in X/Y and $[-1, +1]$ in Vulkan Z). Because `spacewarp_mv_flip = 7` negates `(x, y, z)`, we can still verify `cur - prev` vs `prev - cur` live on Quest 3 in 5 seconds via `adb shell setprop` (§4.6).

### 4.2 Coordinate Spaces & Conventions in WiVRn (Vulkan)

Verified directly in `client/scene.cpp:119–148`, `client/foveation.cpp:74`, and `client/scenes/stream.cpp:1506–1523`:

1. **OpenXR World Space** (`application::space(xr::spaces::world)` = `STAGE`, right-handed):
   - `view_info.pose[v] = (q_v, p_v)` maps a point from **eye/view space** to **world space**:
     $$P_{\text{world}} = R(q_v)\, P_{\text{view}} + p_v$$
   - View space is right-handed: $+X$ right, $+Y$ up, $-Z$ forward (positive depth $d = -z_{\text{view}} > 0$).
   - Note on `height_offset_space` (`client/scenes/stream_tracking.cpp:321–326`): Tracking poses sent to PC are located in `STAGE` shifted by $(0, -\text{offset}, 0)$, and returned verbatim in `view_info.pose[v]`. As long as `height_offset` is unchanged between frame $t-1$ and frame $t$, the constant translation cancels identically in $p_{\text{cur}} - p_{\text{prev}}$. If `height_offset` changes mid-stream, Trigger #7 (§5.2) asserts `FRAME_SKIP_BIT`.
   - Note on `glm_cast` bug in `client/utils/glm_cast.h:29–32`: `glm_cast(const glm::quat &)` constructs `XrQuaternionf(q.w, q.x, q.y, q.z)` with `w` in the `.x` slot! **Do NOT use `glm_cast` for quaternions**; always construct `glm::dquat(q.w, q.x, q.y, q.z)` and `XrQuaternionf{.x=..., .y=..., .z=..., .w=...}` explicitly.
2. **OpenXR Asymmetric Frustum (`XrFovf`)**:
   - $l = \tan(\text{angleLeft}) < 0$, $r = \tan(\text{angleRight}) > 0$, $t = \tan(\text{angleUp}) > 0$, $b = \tan(\text{angleDown}) < 0$.
3. **Vulkan Viewport & NDC Convention** (positive height viewport, `minDepth = 0.0`, `maxDepth = 1.0`):
   - Texture/framebuffer UV $(u, v) \in [0, 1]^2$: $u = 0$ is left (`angleLeft`), $u = 1$ is right (`angleRight`); $v = 0$ is **top** (`angleUp`, $+Y_{\text{view}}$), $v = 1$ is **bottom** (`angleDown`, $-Y_{\text{view}}$).
   - Vulkan NDC:
     $$x_{\text{ndc}} = 2u - 1 \in [-1, +1] \;\;(-1 = \text{left},\; +1 = \text{right})$$
     $$y_{\text{ndc}} = 2v - 1 \in [-1, +1] \;\;(-1 = \text{top / angleUp},\; +1 = \text{bottom / angleDown})$$
     $$z_{\text{ndc}} \in [0, 1] \;\;(0 = z_n,\; 1 = z_f \text{ under Standard-Z})$$

### 4.3 Standard-Z vs Reversed-Z Decision

| Aspect | Standard-Z (`nearZ = 0.05`, `farZ = 1000.0`, `0 = near, 1 = far`) | Reversed-Z (`nearZ = 1000.0 / ∞`, `farZ = 0.05`, `1 = near, 0 = far`) |
|---|---|---|
| OpenXR runtime compatibility (Quest 3 + PICO 4) | **Universal** (`nearZ < farZ`, finite, zero risk of runtime rejecting `nearZ > farZ` or `INFINITY`) | Requires runtime support for `nearZ > farZ` / `INFINITY`; risky across vendors |
| Depth precision with `VK_FORMAT_D32_SFLOAT` | `< 0.5 mm` @ 10 m, `< 1.2 cm` @ 50 m (far finer than 1/4-res AppSW grid) | Even higher at >100 m (irrelevant for stereo parallax) |
| Stage 2 (`02-stage2-server-protocol-design.md` §4.1–4.2) alignment | **Exact 1:1 match** (Stage 2 normalizes all server inputs to finite `out_near < out_far` and decodes `d16_log_depth` to linear meters $d$) | Would require extra inversion |

**Decision**: Standardize Stage 1 and Stage 2 on **finite Standard-Z** (`minDepth = 0.0f`, `maxDepth = 1.0f`, `nearZ < farZ`, default `nearZ = 0.05f`, `farZ = 1000.0f`), with `VK_FORMAT_D32_SFLOAT` preferred.

### 4.4 Step-by-Step Mathematical Derivation

#### Step 1: Vulkan Standard-Z Projection Matrix $P(\text{fov}, z_n, z_f)$ (CPU, `double`)
Column-major GLM `glm::dmat4` (verified identical to `client/scene.cpp:129–134` in columns 0, 1, and X/Y/W of column 2, with finite Standard-Z `[0, 1]` in row 2):

$$P(\text{fov}, z_n, z_f) = \begin{pmatrix}
\frac{2}{r - l} & 0 & \frac{r + l}{r - l} & 0 \\
0 & \frac{2}{b - t} & \frac{t + b}{b - t} & 0 \\
0 & 0 & -\frac{z_f}{z_f - z_n} & -\frac{z_f z_n}{z_f - z_n} \\
0 & 0 & -1 & 0
\end{pmatrix}$$

Verify for $P_{\text{view}} = (x_v, y_v, -d, 1)^T$ ($d > 0$):
- $w_c = d$
- $x_{\text{ndc}} = \frac{2(x_v/d) - (r+l)}{r - l} \implies x_v/d = l \mapsto -1,\; x_v/d = r \mapsto +1$.
- $y_{\text{ndc}} = \frac{2(y_v/d) - (t+b)}{b - t} \implies y_v/d = t \mapsto -1\;(\text{top}),\; y_v/d = b \mapsto +1\;(\text{bottom})$.
- $z_{\text{ndc}}(d) = \frac{z_f (d - z_n)}{d (z_f - z_n)} \implies d = z_n \mapsto 0.0,\; d = z_f \mapsto 1.0$.

#### Step 2: Relative Eye-to-Previous-Clip Matrix $M_{\text{prev\_clip}\leftarrow\text{cur\_view}}$ (CPU, `double`)
Per Meta's `XR_FB_space_warp` specification, `appSpaceDeltaPose` is:
$$T_{\Delta} = T_{\text{app,prev}}^{-1} \cdot T_{\text{app,cur}}$$
so a static world point expressed in current app space $P_{\text{app,cur}}$ maps to previous app space as $P_{\text{app,prev}} = T_{\Delta}\, P_{\text{app,cur}}$. (In WiVRn Stage 1–3, `xr::spaces::world` is stationary relative to tracking space, so $T_{\Delta} = I$, i.e. `appSpaceDeltaPose = {{0,0,0,1}, {0,0,0}}`.)

Let $T_{\text{cur}} = T(p_{\text{cur}}) R(q_{\text{cur}})$ and $T_{\text{prev}} = T(p_{\text{prev}}) R(q_{\text{prev}})$ for eye `v`. Then:
$$P_{\text{view,prev}} = T_{\text{prev}}^{-1} \cdot T_{\Delta} \cdot T_{\text{cur}} \cdot P_{\text{view,cur}}$$
When $T_{\Delta} = I$, compute the relative rigid transform directly in `double` to avoid catastrophic float32 cancellation far from the stage origin:
$$q_{\text{rel}} = q_{\text{prev}}^{-1} \cdot q_{\text{cur}}, \qquad t_{\text{rel}} = q_{\text{prev}}^{-1} \cdot (p_{\text{cur}} - p_{\text{prev}})$$
$$T_{\text{prev\_view}\leftarrow\text{cur\_view}} = \begin{pmatrix} R(q_{\text{rel}}) & t_{\text{rel}} \\ 0 & 1 \end{pmatrix}$$
(For general non-identity `appSpaceDeltaPose`, compute `T_prev_view_from_cur_view = pose_to_view_dmat4(prev_pose) * pose_to_dmat4(app_space_delta_pose) * pose_to_dmat4(cur_pose)` in `double`.)

Then fold in $P_{\text{prev}} = P(\text{prev\_fov}[v], z_{n,\text{prev}}, z_{f,\text{prev}})$:
$$M_{\text{prev\_clip}\leftarrow\text{cur\_view}}[v] = \text{glm::mat4}\!\left(P_{\text{prev}} \cdot T_{\text{prev\_view}\leftarrow\text{cur\_view}}\right)$$

#### Step 3: Per-Pixel Unprojection & Reprojection (GPU Fragment Shader)
We reconstruct $P_{\text{view,cur}}$ **directly** from pixel UV $(u, v) \in (0, 1)^2$ and positive linear depth $d > 0$ — avoiding $P_{\text{cur}}^{-1}$ entirely (zero Standard-Z condition-number precision loss at large $z_f / z_n$!):

1. **Current linear depth $d$ & Standard-Z $z_{\text{ndc,cur}}$**:
   - **Stage 1 (`depth_mode == 0`)**: $d = \text{clamp}(\text{const\_depth\_m}, z_n, z_f)$, $z_{\text{ndc,cur}} = \text{clamp}\!\left(\frac{z_f(d - z_n)}{d(z_f - z_n)}, 0.0, 1.0\right)$ (precomputed on CPU in `pc.mv_scale.w` and written via `gl_Position.z`; clamping strictly to `[0.0f, 1.0f]` guarantees floating-point rounding at $d = z_n$ or $d = z_f$ can never clip the fullscreen triangle against Vulkan's `[0, w]` depth volume!).
   - **Stage 2 (`depth_mode == 1`, `d16_log_depth`)**: sample $s = \text{texture}(\text{depth\_rx}, (u, v, \text{view})).r \in [0, 1]$, then $d = z_n \cdot 2^{s \cdot \log_2(z_f / z_n)}$, $z_{\text{ndc,cur}} = \text{clamp}\!\left(\frac{z_f(d - z_n)}{d(z_f - z_n)}, 0, 1\right)$, write `gl_FragDepth = z_ndc_cur`.
   - **Stage 2 (`depth_mode == 2`, `d16_unorm_standard`)**: sample $z_{\text{ndc,cur}} = \text{texture}(\text{depth\_rx}, (u, v, \text{view})).r$, then $d = \frac{z_n z_f}{z_f - z_{\text{ndc,cur}}(z_f - z_n)}$, write `gl_FragDepth = z_ndc_cur`.
2. **Current view-space point**:
   $$P_{\text{view,cur}} = \begin{pmatrix} \text{mix}(l_{\text{cur}}, r_{\text{cur}}, u) \cdot d \\ \text{mix}(t_{\text{cur}}, b_{\text{cur}}, v) \cdot d \\ -d \\ 1.0 \end{pmatrix}$$
   *(Notice: because $u \in [0,1]$ maps $l \to r$ and $v \in [0,1]$ maps $t \to b$, projecting $P_{\text{view,cur}}$ by $P_{\text{cur}}$ recovers $\text{ndc\_cur} = (2u - 1,\; 2v - 1,\; z_{\text{ndc,cur}})$ identically!)*
3. **Previous NDC position**:
   $$q_{\text{prev}} = M_{\text{prev\_clip}\leftarrow\text{cur\_view}} \cdot P_{\text{view,cur}}$$
   - Guard against points behind the previous camera plane: if `q_prev.w <= 1e-4` (or `flags & 1u != 0` i.e. `frame_skip`), output `vec4(0.0)`.
   - Otherwise:
     $$\text{ndc\_prev} = \frac{q_{\text{prev}}.\text{xyz}}{q_{\text{prev}}.w}$$
4. **3D Motion Vector Output**:
   $$\text{ndc\_cur} = (2u - 1,\; 2v - 1,\; z_{\text{ndc,cur}})$$
   $$\text{outMotionVector} = \text{vec4}\!\left((\text{ndc\_cur} - \text{ndc\_prev}) \cdot \text{mv\_scale.xyz},\; 0.0\right)$$

### 4.5 Worked Sanity Verification (Static Point at $P_{\text{world}} = (0, 0, -2.0)$, Symmetric FOV $l=-1, r=1, t=1, b=-1$, $z_n=0.05, z_f=1000$)

| Motion Between Frame $t-1$ and Frame $t$ | $P_{\text{view,cur}}$ | $\text{ndc\_cur}$ (Vulkan) | $\text{ndc\_prev}$ (Vulkan) | Raw MV $= \text{ndc\_cur} - \text{ndc\_prev}$ | Physical Check |
|---|---|---|---|---|---|
| **Stationary** ($p_{\text{cur}}=p_{\text{prev}}$, $q_{\text{cur}}=q_{\text{prev}}$) | $(0, 0, -2.0)$ | $(0, 0, 0.975049)$ | $(0, 0, 0.975049)$ | $(0, 0, 0)$ | Exact zero ✓ |
| **Head translates RIGHT** ($+0.2\text{ m}$ in $+X$) | $(-0.2, 0, -2.0)$ | $(-0.1, 0, 0.975049)$ | $(0, 0, 0.975049)$ | $(-0.1, 0, 0)$ | Object moved left on screen → extrapolates further left ✓ |
| **Head translates UP** ($+0.2\text{ m}$ in $+Y$) | $(0, -0.2, -2.0)$ | $(0, +0.1, 0.975049)$ | $(0, 0, 0.975049)$ | $(0, +0.1, 0)$ | Object moved down (`+Y` in Vulkan Y-down NDC); if runtime expects OpenGL Y-up, `spacewarp_mv_flip=2` flips to $-0.1$ ✓ |
| **Head translates FORWARD** ($-0.2\text{ m}$ in $-Z$) | $(0, 0, -1.8)$ | $(0, 0, 0.972271)$ | $(0, 0, 0.975049)$ | $(0, 0, -0.002778)$ | Object moved closer toward near plane ($0$) ✓ |
| **Head yaws LEFT** ($+5^\circ$ around $+Y$) | $(+0.1743, 0, -1.9924)$ | $(+0.0875, 0, 0.974954)$ | $(0, 0, 0.975049)$ | $(+0.0875, 0, -0.000095)$ | Object moved right on screen ✓ |

### 4.6 Calibration Bitmask (`spacewarp_mv_flip`) & 60-Second Quest 3 Verification Protocol

Because Vulkan Y-down vs OpenGL Y-up NDC, `cur - prev` vs `prev - cur`, and Z-range conventions (`[0, 1]` vs `[-1, 1]`) are the #1 source of AppSW bringup bugs across runtimes, `spacewarp_mv_flip` maps cleanly on CPU to `pc.mv_scale.xyz` (zero shader branches!):

| `spacewarp_mv_flip` Bit | Value | Transform on `mv` | Hypothesis Tested |
|---|---|---|---|
| Default | `0` | `( +1,  +1,  +1)` | Canonical Vulkan `XR_FB_space_warp` (`cur_ndc - prev_ndc`, Vulkan Y-down, Z `[0,1]`) |
| Bit 0 | `1` (`0x01`) | `mv.x *= -1` | X-axis sign inversion |
| Bit 1 | `2` (`0x02`) | `mv.y *= -1` | **OpenGL Y-up NDC** vs **Vulkan Y-down NDC** |
| Bit 2 | `4` (`0x04`) | `mv.z *= -1` | Z-axis sign inversion |
| Bits 0\|1\|2 | `7` (`0x07`) | `mv.xyz *= -1` | **`prev_ndc - cur_ndc`** vs `cur_ndc - prev_ndc` |
| Bit 3 | `8` (`0x08`) | `mv.xy *= 0.5` | UV `[0,1]` delta (`[-1,1]`) vs NDC `[-1,1]` delta (`[-2,2]`) |
| Bit 4 | `16` (`0x10`) | `mv.z *= 2.0` | OpenGL Z `[-1,1]` delta vs Vulkan Z `[0,1]` delta |
| Bit 5 | `32` (`0x20`) | `mv.xyz = 0` | Zero-MV isolation (depth-only PTW baseline) |

**60-Second On-Device Calibration Procedure (Quest 3, 45→90 Hz, standing ~2.0 m from a high-contrast static target such as text/grid):**
1. **Confirm AppSW Activation**: Open OVR Metrics Tool → verify display refresh = `90 Hz`, app FPS = `45 fps`, and AppSW indicator active. Toggle `adb shell setprop debug.wivrn.spacewarp_debug_force_skip 1` and back to `0` to verify noticeable difference when synthesis is inhibited.
2. **Horizontal Translation Test (X sign & XY scale)**: Strafe head smoothly left/right while staring at the 2.0 m target.
   - If the 2.0 m target is rock-steady (no judder/double-image) → X sign & scale (`0`) are correct!
   - If target doubles violently / jumps backwards on every synthesized frame → test `adb shell setprop debug.wivrn.spacewarp_mv_flip 7` (flips `cur - prev` to `prev - cur`).
   - If target moves half as far or overshoots by 2× → test `| 8` (`xy * 0.5`).
3. **Vertical Translation Test (Y sign)**: Bob head smoothly up/down while staring at the 2.0 m target.
   - Compare `spacewarp_mv_flip = <step2_val>` vs `<step2_val> | 2` (toggles Vulkan Y-down vs OpenGL Y-up). Keep whichever makes the 2.0 m target razor-sharp during vertical bobbing.
4. **Depth Scaling Test (Z sign & range)**: Lean smoothly forward/backward toward the 2.0 m target; compare `0`, `| 4`, and `| 16`, and record final winning value in `PLAN-spacewarp.md` §6.2 (then bake that default into `stream_spacewarp.cpp`!).

---

## 5. `FRAME_SKIP_BIT` State Machine & Clean Enable/Disable Lifecycle

### 5.1 Lifecycle State Diagram

```mermaid
stateDiagram-v2
    [*] --> Disabled: stream created (fps_divider == 1 or unsupported)

    Disabled --> ArmedSkip: want_spacewarp becomes true\n(before xrBeginFrame: ensure_spacewarp() creates swapchains + pipeline)
    Disabled --> InitFailed: xrCreateSwapchain or format check throws\n(log error, fall back to Stage 0 half-FPS)

    ArmedSkip --> Active: render_frame == true AND\nvalid non-discontinuous frame submitted\n(this frame submits WITH FRAME_SKIP_BIT;\nrecords prev_pose/prev_fov/prev_frame_idx)

    Active --> Active: Normal consecutive new frame\n(cur_frame_idx == prev_frame_idx + 1,\npose delta within bounds)\n-> layerFlags = 0
    Active --> ArmedSkip: Any discontinuity trigger (§5.2)\n-> this frame submits WITH FRAME_SKIP_BIT\n(updates prev state if frame valid)

    Active --> Paused: is_gui_interactable() == true OR\n(cropped && !allow_cropped_fov) OR\n!shouldRender / empty decoders\n(DO NOT submit SpaceWarpInfo; reset_history())
    ArmedSkip --> Paused: Same pause conditions
    Paused --> ArmedSkip: Pause condition clears\n(first resumed frame gets FRAME_SKIP_BIT)

    Active --> Disabled: fps_divider -> 1 OR spacewarp_enabled -> false OR on_unfocused()\n(before xrBeginFrame: waitIdle + destroy swapchains)
    ArmedSkip --> Disabled: Same disable conditions
    Paused --> Disabled: Same disable conditions
```

### 5.2 Complete `XR_COMPOSITION_LAYER_SPACE_WARP_INFO_FRAME_SKIP_BIT_FB` Trigger Table

When SpaceWarp **is** submitted on a rendered frame (`submit_spacewarp == true`), set `frame_skip = true` (`layerFlags = XR_COMPOSITION_LAYER_SPACE_WARP_INFO_FRAME_SKIP_BIT_FB`, shader writes `outMotionVector = vec4(0.0)` while still writing valid depth) if **any** of the following conditions trigger:

| # | Trigger | Detection in `stream` / `stream_spacewarp` | History Update Action |
|---|---|---|---|
| 1 | **First SpaceWarp frame** (startup, `fps_divider` `1→2`, `on_focused()`, `setup()`) | `!history.valid` | Store `cur` as new `prev` |
| 2 | **Resume after pause** (closing interactable GUI, leaving cropped FOV, resuming from `!shouldRender`) | `spacewarp->reset_history()` called whenever SpaceWarp submission is skipped/paused | Store `cur` as new `prev` |
| 3 | **Duplicate video frame submitted** (e.g. PICO `discard_frame == false` or server stall) | `cur_frame_idx == history.frame_index` or `blit_handles[0]->feedback.times_displayed >= 2` | Keep `history` unchanged (still points to last unique frame) |
| 4 | **Server dropped frame / non-monotonic index / display-time jump** | `cur_frame_idx <= history.frame_index` or `cur_frame_idx - history.frame_index > 1` or `(predicted_display_time - history.display_time) > (period * active_fps_divider * 5 / 2)` | Store `cur` as new `prev` (so next normal frame resumes cleanly!) |
| 5 | **Reference space recenter** | `stream::on_xr_event()` receives `XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING` (for **either** `STAGE` or `LOCAL`!) → sets `std::atomic<bool> spacewarp_discontinuity = true` (consumed via `.exchange(false)`) | Store `cur` as new `prev` |
| 6 | **Player height offset / posture change** | `std::abs(config.get_height_offset() - history.height_offset) > 1e-4f` | Store `cur` + new `height_offset` |
| 7 | **Large pose jump / teleport / tracking glitch** | For either eye `v ∈ {0, 1}`: `glm::length(p_cur - p_prev) > 0.5f` m OR quaternion angle `2.0 * acos(clamp(abs(dot(q_prev, q_cur)), 0.0, 1.0)) > glm::radians(45.0)` | Store `cur` as new `prev` |
| 8 | **Invalid pose / NaN / mismatched or missing eye `frame_index`** | `not current_blit_handles[0] or not current_blit_handles[1]`, non-finite pose/FOV, `length(q) < 0.5`, or `current_blit_handles[0]->feedback.frame_index != current_blit_handles[1]->feedback.frame_index` | `history.valid = false` (do not poison `prev`!) |
| 9 | **Color swapchain recreation / FOV crop toggle / `use_alpha` toggle** | `ensure_swapchain()` recreated swapchain, `cropped != history.cropped`, or `use_alpha != history.use_alpha` | Store `cur` as new `prev` |
| 10 | **Stage 2 depth missing / server discontinuity flag** | `depth_input.discontinuity` or Stage 2 packet loss fallback (`02-stage2-server-protocol-design.md` §6.2) | Store `cur` as new `prev` |
| 11 | **Calibration debug force-skip** | `spacewarp_debug_force_skip == true` | Store `cur` as new `prev` |

### 5.3 Exact Integration Points in Post-Stage-0 `client/scenes/stream.cpp`

Aligned with the exact post-Stage-0 line structure of `client/scenes/stream.cpp`:

1. **`stream.h` private members**:
   ```cpp
   std::optional<stream_spacewarp> spacewarp;
   bool spacewarp_init_failed = false;
   std::atomic<bool> spacewarp_discontinuity = false;
   void ensure_spacewarp(bool enable);
   ```
2. **`stream::on_xr_event()` (`stream.cpp:1857–1860`)**:
   - On `XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING`: always set `spacewarp_discontinuity = true;` (in addition to existing `LOCAL` → `recenter_requested = true`).
3. **`stream::on_unfocused()` (`stream.cpp:604–614`)**:
   - Wait for `*fence` (or `device.waitIdle()`), then `spacewarp.reset();` and `spacewarp_discontinuity = true;`.
4. **`stream::setup()` (`stream.cpp:1674–1676`)**:
   - If `spacewarp`, call `spacewarp->reset_history();` (stream reconfigured / new decoders).
5. **`stream::render()` early-return (`stream.cpp:1056–1062`)**:
   - When `not frame_state.shouldRender or decoders[0].empty() or decoders[1].empty() or state_ == state::shutdown`: call `if (spacewarp) spacewarp->reset_history();` before early return.
6. **Before `session.begin_frame()` (`stream.cpp:1138`, right after `ensure_swapchain(...)`)**:
   - Compute:
     ```cpp
     const uint32_t fps_div = sync_fps_divider();
     const bool want_spacewarp =
             fps_div > 1 and
             system.space_warp_supported() and
             application::get_hmd_traits().spacewarp_enabled;
     ensure_spacewarp(want_spacewarp);
     ```
   - `ensure_spacewarp(bool enable)`:
     - If `enable and not spacewarp and not spacewarp_init_failed`: construct `spacewarp.emplace(instance, system, session, device, physical_device);` inside `try { ... } catch (std::exception & e)` (on failure: `spdlog::error("Disabling XR_FB_space_warp: {}", e.what()); spacewarp_init_failed = true;`).
     - If `not enable and spacewarp`: `device.waitIdle(); spacewarp.reset();` (cleanly frees MV/Depth swapchains outside `xrBeginFrame`).
     - *Note on runtime `debug.wivrn.spacewarp_enabled` hot-reload*: keep `spacewarp` alive while `fps_div > 1` so `spacewarp->poll_live_properties()` continues to run unconditionally every rendered frame (avoiding a latch deadlock when toggling `debug.wivrn.spacewarp_enabled` `1 → 0 → 1`); only `submit_spacewarp` is gated on `spacewarp->live_enabled()`.
7. **Inside `if (render_frame)` (`stream.cpp:1307–1546`)**:
   - **CRITICAL INVARIANT**: When `render_frame == false` (the skipped odd vsync on Quest 3 with `discard_frame == true`), **do NOT acquire or release `mv_swapchain` or `depth_swapchain`**, and **do NOT** call `spacewarp->reset_history()`! Skipping the odd vsync is the *normal* half-FPS cadence!
   - When `render_frame == true`:
     - First, poll live calibration properties unconditionally so `spacewarp_enabled` can always toggle both `1 → 0` and `0 → 1`:
       ```cpp
       if (spacewarp)
           spacewarp->poll_live_properties();
       ```
     - Check whether SpaceWarp should be submitted on **this** rendered frame:
       ```cpp
       const bool frame_cropped = foveation_center.is_cropped(fov, valid_fov);
       const bool submit_spacewarp =
               spacewarp.has_value() and
               spacewarp->live_enabled() and
               not is_gui_interactable() and
               (not frame_cropped or application::get_hmd_traits().spacewarp_allow_cropped_fov);
       ```
     - If `not submit_spacewarp`:
       - If `spacewarp`, call `spacewarp->reset_history();` (cleanly pauses AppSW while GUI is interactable, `live_enabled()` is false, or cropped FOV is active).
     - If `submit_spacewarp`:
       - Right after `defoveator->defoveate(...)` (line 1393) and BEFORE `command_buffer.writeTimestamp(..., 1)` (line 1430):
         1. Acquire & wait MV + Depth swapchains into an RAII guard `std::optional<stream_spacewarp::acquired_frame> sw_frame = spacewarp->acquire();` (internally, if `mv_swapchain.acquire()` succeeds and `depth_swapchain.acquire()` or either `wait()` throws, `acquire()` catches and immediately calls `release()` on every already-acquired swapchain before rethrowing — zero leaked swapchain images on partial failure!).
         2. Record SpaceWarp RenderPass into the **same `command_buffer`** (`space_warp_info = spacewarp->record(command_buffer, *sw_frame, frame_input);`).
            - Total client GPU time (`defoveate + spacewarp`) is automatically captured by `query_pool` timestamp `1` and submitted in the **single** `queue.lock()->submit(submit_info, *fence)` at line 1458!
         3. Right after `queue.lock()->submit(submit_info, *fence)` and `swapchain.release()` (line 1463):
            - Call `sw_frame->release();` (releases both `mv_swapchain` and `depth_swapchain` and disarms the RAII guard; if an exception occurs between `acquire()` and `release()`, `~acquired_frame()` automatically releases both swapchains!).
         4. Right after `add_projection_layer(...)` for the streamed content (line 1523):
            ```cpp
            if (space_warp_info)
                set_space_warp(*space_warp_info);
            ```
8. **Hardware Compatibility Notes (Quest 3 vs PICO 4 / 4 Ultra)**:
   - **Quest 3 (`discard_frame = true`)**: On odd vsyncs `should_render() == false` → `xrBeginFrame` is discarded on next loop, `mv_swapchain`/`depth_swapchain` are untouched, and Quest 3 receives true half-rate submissions with `XrCompositionLayerSpaceWarpInfoFB` → compositor synthesizes intermediate frames at 2× rate.
   - **PICO 4 / 4 Ultra (`discard_frame = false`)**: Trigger #3 (`cur_frame_idx == history.frame_index`) guarantees that if PICO submits a duplicate frame at full rate, `FRAME_SKIP_BIT` is asserted rather than corrupting velocity. If on-device PICO testing shows PICO's `XR_FB_space_warp` runtime throttles `xrWaitFrame` automatically to half-rate when `XrCompositionLayerSpaceWarpInfoFB` is chained, both `cur_frame_idx` and cadence will advance 1:1 automatically!

---

## 6. Complete `stream_spacewarp` Design & Shader Specification

### 6.1 Shared 128-Byte Push-Constant Contract (Stage 1 + Stage 2)

Fits strictly within Vulkan 1.0's guaranteed minimum `maxPushConstantsSize = 128` bytes (`std430` layout, zero hidden padding):

```cpp
struct spacewarp_push_constants
{
	glm::mat4 prev_clip_from_cur_view; // offset   0, size 64: P_prev * V_prev * T_delta * V_cur^-1
	glm::vec4 cur_tan_lr_tb;           // offset  64, size 16: (tan(L), tan(R), tan(U), tan(D)) of cur_fov[view]
	glm::vec4 depth_params;            // offset  80, size 16: (near_z, far_z, const_depth_m, log2(far_z / near_z))
	glm::vec4 mv_scale;                // offset  96, size 16: (scale_x, scale_y, scale_z, const_ndc_z)
	uint32_t view_index;               // offset 112, size  4: 0 (left) or 1 (right)
	uint32_t depth_mode;               // offset 116, size  4: 0 = const_m, 1 = d16_log_depth, 2 = d16_unorm_standard
	uint32_t flags;                    // offset 120, size  4: bit 0 = frame_skip (output vec4(0) MV)
	uint32_t reserved;                 // offset 124, size  4: 0
};
static_assert(sizeof(spacewarp_push_constants) == 128);
```

### 6.2 Stage 1 Shader (`client/shaders/spacewarp.glsl`)

Auto-compiled by `cmake/CompileGLSL.cmake` into `"spacewarp.vert"` (`-DVERT_SHADER`) and `"spacewarp.frag"` (`-DFRAG_SHADER`) with zero `CMakeLists.txt` edits:

```glsl
#version 450

layout(push_constant) uniform pc_t
{
	mat4 prev_clip_from_cur_view;
	vec4 cur_tan_lr_tb; // (l, r, t, b)
	vec4 depth_params;  // (near_z, far_z, const_depth_m, log2_far_over_near)
	vec4 mv_scale;      // (scale_x, scale_y, scale_z, const_ndc_z)
	uint view_index;
	uint depth_mode;
	uint flags;         // bit 0: frame_skip
	uint reserved;
} pc;

#ifdef VERT_SHADER

layout(location = 0) out vec2 outUV;

void main()
{
	// Vertex-less fullscreen triangle covering Vulkan NDC [-1, 1] x [-1, 1]
	// Vertex 0: uv=(0,0) -> (-1,-1) [top-left]
	// Vertex 1: uv=(2,0) -> (+3,-1)
	// Vertex 2: uv=(0,2) -> (-1,+3)
	vec2 uv = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
	outUV = uv;
	// Stage 1: write uniform Standard-Z depth via fixed-function rasterizer
	// (no gl_FragDepth -> preserves Adreno UBWC depth compression)
	gl_Position = vec4(uv * 2.0 - 1.0, pc.mv_scale.w, 1.0);
}

#endif

#ifdef FRAG_SHADER

layout(location = 0) in vec2 inUV;
layout(location = 0) out vec4 outMotionVector;

void main()
{
	if ((pc.flags & 1u) != 0u)
	{
		outMotionVector = vec4(0.0);
		return;
	}

	float d = clamp(pc.depth_params.z, pc.depth_params.x, pc.depth_params.y);
	float z_ndc_cur = pc.mv_scale.w;

	// Reconstruct current eye-space position (right-handed, -Z forward)
	// inUV.x: 0=left(l) -> 1=right(r)
	// inUV.y: 0=top(t=tan(angleUp)) -> 1=bottom(b=tan(angleDown))
	vec2 tan_xy = vec2(
	        mix(pc.cur_tan_lr_tb.x, pc.cur_tan_lr_tb.y, inUV.x),
	        mix(pc.cur_tan_lr_tb.z, pc.cur_tan_lr_tb.w, inUV.y));
	vec4 cur_view_pos = vec4(tan_xy * d, -d, 1.0);

	// Reproject into previous frame's Vulkan clip space
	vec4 prev_clip = pc.prev_clip_from_cur_view * cur_view_pos;
	if (prev_clip.w <= 1e-4)
	{
		outMotionVector = vec4(0.0);
		return;
	}

	vec3 cur_ndc = vec3(inUV * 2.0 - 1.0, z_ndc_cur);
	vec3 prev_ndc = prev_clip.xyz / prev_clip.w;
	vec3 mv = (cur_ndc - prev_ndc) * pc.mv_scale.xyz;

	outMotionVector = vec4(mv, 0.0);
}

#endif
```

### 6.3 Class API (`client/scenes/stream_spacewarp.h`)

```cpp
#pragma once

#include "xr/swapchain.h"
#include <array>
#include <cstdint>
#include <span>
#include <vector>
#include <vulkan/vulkan_raii.hpp>
#include <openxr/openxr.h>

namespace xr
{
class instance;
class session;
class system;
} // namespace xr

class stream_spacewarp
{
public:
	static constexpr uint32_t view_count = 2;

	enum class depth_encoding : uint32_t
	{
		constant_meters = 0,    // Stage 1: constant depth plane (depth_input.const_depth_m)
		d16_log_depth = 1,      // Stage 2: R16_UNORM 2-layer log-quantized depth (02-stage2 §4.2)
		d16_unorm_standard = 2, // Stage 2: R16_UNORM 2-layer standard-Z [0,1] depth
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

		// Stage 2 optional sampled 2-layer R16_UNORM depth texture (nullptr in Stage 1)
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
		bool external_discontinuity = false; // recenter / swapchain recreation

		std::array<XrPosef, view_count> pose{};
		std::array<XrFovf, view_count> fov{};
		XrPosef app_space_delta_pose{
		        .orientation = {0.0f, 0.0f, 0.0f, 1.0f},
		        .position = {0.0f, 0.0f, 0.0f},
		};
		depth_input depth{};
	};

	// RAII swapchain acquire/release guard: prevents partial-failure or mid-frame exception leaks
	class acquired_frame
	{
		friend class stream_spacewarp;
		stream_spacewarp * owner = nullptr;
		int mv_index_ = -1;
		int depth_index_ = -1;
		bool mv_acquired_ = false;
		bool depth_acquired_ = false;

	public:
		acquired_frame() = default;
		acquired_frame(const acquired_frame &) = delete;
		acquired_frame & operator=(const acquired_frame &) = delete;
		acquired_frame(acquired_frame && other) noexcept;
		acquired_frame & operator=(acquired_frame && other) noexcept;
		~acquired_frame(); // calls release() if still armed (catches any exception before submit)

		int mv_index() const { return mv_index_; }
		int depth_index() const { return depth_index_; }
		void release(); // idempotent; releases each acquired swapchain in reverse order
	};

	stream_spacewarp(
	        xr::instance & instance,
	        xr::system & system,
	        xr::session & session,
	        vk::raii::Device & device,
	        vk::raii::PhysicalDevice & physical_device);
	~stream_spacewarp();

	stream_spacewarp(const stream_spacewarp &) = delete;
	stream_spacewarp & operator=(const stream_spacewarp &) = delete;

	XrExtent2Di extent() const { return mv_extent; }
	vk::Format mv_format() const { return mv_format_; }
	vk::Format depth_format() const { return depth_format_; }
	bool live_enabled() const { return live_enabled_; }

	// Call unconditionally once per rendered frame before checking live_enabled()
	void poll_live_properties();
	void reset_history();

	// Acquire & wait both swapchains with partial-failure rollback (only call inside render_frame == true when submitting)
	acquired_frame acquire();
	// Record single-pass per-eye MV + Depth render pass and return OpenXR view info array
	std::array<XrCompositionLayerSpaceWarpInfoFB, view_count> record(
	        vk::raii::CommandBuffer & cmd,
	        const acquired_frame & acquired,
	        const frame_input & input);

private:
	struct history_state
	{
		bool valid = false;
		uint64_t frame_index = 0;
		XrTime display_time = 0;
		float height_offset = 0.0f;
		bool cropped = false;
		bool use_alpha = false;
		depth_encoding depth_mode = depth_encoding::constant_meters;
		std::array<XrPosef, view_count> pose{};
		std::array<XrFovf, view_count> fov{};
		std::array<float, view_count> near_z{0.05f, 0.05f};
		std::array<float, view_count> far_z{1000.0f, 1000.0f};
	};

	vk::raii::Device & device;
	XrExtent2Di mv_extent{};
	vk::Format mv_format_ = vk::Format::eUndefined;
	vk::Format depth_format_ = vk::Format::eUndefined;

	// Destruction order: framebuffers -> image_views -> pipelines -> layouts -> renderpass -> swapchains
	xr::swapchain mv_swapchain;
	xr::swapchain depth_swapchain;
	vk::raii::RenderPass renderpass = nullptr;
	vk::raii::PipelineLayout pipeline_layout = nullptr;
	vk::raii::Pipeline pipeline_const = nullptr;
	std::vector<vk::raii::ImageView> mv_image_views;
	std::vector<vk::raii::ImageView> depth_image_views;
	std::vector<vk::raii::Framebuffer> framebuffers;

	history_state history{};

	// Live calibration cache (refreshed ~1 Hz on Android via poll_live_properties())
	bool live_enabled_ = true;
	uint32_t live_mv_flip_ = 0;
	float live_const_depth_m_ = 2.0f;
	float live_near_z_ = 0.05f;
	float live_far_z_ = 1000.0f;
	bool live_force_skip_ = false;
	uint32_t prop_poll_counter_ = 0;

	vk::Framebuffer get_framebuffer(int mv_idx, int depth_idx, uint32_t view);
};
```

---

## 7. Stage 2 Interface Contract (Real Depth Plug-In)

This blueprint is explicitly co-designed with [`docs/spacewarp/02-stage2-server-protocol-design.md`](./02-stage2-server-protocol-design.md) (§4.2, §6.1–6.3) so Stage 2 plugs in with **zero changes** to `application.cpp`, `xr/system.*`, `scene.*`, swapchain creation, `VkRenderPass`, `VkFramebuffer` cache, or `FRAME_SKIP_BIT` machinery:

1. **Additions inside `stream_spacewarp` in Stage 2** (strictly additive):
   - Add `upload_depth(vk::raii::CommandBuffer & cmd, uint16_t width, uint16_t height, std::span<const uint16_t> planar_stereo_pixels)` owning:
     - `image_allocation depth_rx_image` (`e2D`, `eR16Unorm`, `arrayLayers = 2`, `usage = eTransferDst | eSampled`, lazily recreated on resolution change — safe because `stream.cpp:1082` already waited on `*fence`);
     - `vk::raii::ImageView depth_rx_view` (`e2DArray`, `layerCount = 2`, `aspectMask = eColor`);
     - `vk::raii::Sampler depth_rx_sampler` (**MUST be `vk::Filter::eNearest` + `vk::SamplerAddressMode::eClampToEdge`** — never bilinear-filter depth!);
     - `buffer_allocation depth_upload_buf` (`HOST_VISIBLE | HOST_COHERENT`, persistently mapped, `2 * w * h * sizeof(uint16_t)`).
   - Add one `VK_KHR_push_descriptor` `DescriptorSetLayout` (`binding 0 = eCombinedImageSampler`, `eFragment`), `pipeline_layout_depth`, and `pipeline_depth` using existing `"spacewarp.vert"` + new `client/shaders/spacewarp_depth.frag.glsl`:
     ```glsl
     #version 450
     layout(set = 0, binding = 0) uniform sampler2DArray depth_rx;
     layout(push_constant) uniform pc_t { /* identical 128-byte block */ } pc;
     layout(location = 0) in vec2 inUV;
     layout(location = 0) out vec4 outMotionVector;

     void main()
     {
         float raw = texture(depth_rx, vec3(inUV, float(pc.view_index))).r;
         float zn = pc.depth_params.x;
         float zf = pc.depth_params.y;
         float d;
         float z_ndc_cur;
         if (pc.depth_mode == 1u) {
             // d16_log_depth (02-stage2 §4.2)
             d = zn * exp2(raw * pc.depth_params.w);
             z_ndc_cur = clamp((zf * (d - zn)) / (d * (zf - zn)), 0.0, 1.0);
         } else {
             // d16_unorm_standard
             z_ndc_cur = clamp(raw, 0.0, 1.0);
             d = (zn * zf) / max(zf - z_ndc_cur * (zf - zn), 1e-6);
         }
         gl_FragDepth = z_ndc_cur;

         if ((pc.flags & 1u) != 0u) {
             outMotionVector = vec4(0.0);
             return;
         }
         vec2 tan_xy = vec2(
                 mix(pc.cur_tan_lr_tb.x, pc.cur_tan_lr_tb.y, inUV.x),
                 mix(pc.cur_tan_lr_tb.z, pc.cur_tan_lr_tb.w, inUV.y));
         vec4 prev_clip = pc.prev_clip_from_cur_view * vec4(tan_xy * d, -d, 1.0);
         if (prev_clip.w <= 1e-4) {
             outMotionVector = vec4(0.0);
             return;
         }
         vec3 cur_ndc = vec3(inUV * 2.0 - 1.0, z_ndc_cur);
         vec3 prev_ndc = prev_clip.xyz / prev_clip.w;
         outMotionVector = vec4((cur_ndc - prev_ndc) * pc.mv_scale.xyz, 0.0);
     }
     ```
2. **Per-Frame Seamless Fallback (Zero Stalls, Zero Rebuilds)**:
   - When `depth_input.mode != constant_meters && depth_input.image_view`: `record()` sets `pc.mv_scale.w = 0.0f` (guaranteeing shared `spacewarp.vert`'s `gl_Position.z = pc.mv_scale.w` stays strictly inside Vulkan's `[0, w]` depth clip range so the fullscreen triangle is never depth-clipped before `spacewarp_depth.frag.glsl` writes `gl_FragDepth`), binds `pipeline_depth`, and calls `cmd.pushDescriptorSetKHR(...)` for `depth_rx`.
   - When a depth packet is dropped/late or no depth stream is active: `stream.cpp` passes `depth_input.mode = constant_meters` (plus `discontinuity = true` during active-stream single-frame drops per `02-stage2` §6.2), and `record()` computes clamped `pc.mv_scale.w = std::clamp(const_ndc_z, 0.0f, 1.0f)` and binds `pipeline_const` inside the exact same RenderPass — zero swapchain recreation and zero video-frame stalls!
   - Also notice `history.depth_mode`: switching between `constant_meters` and `d16_log_depth` triggers `FRAME_SKIP_BIT` on the single transition frame (`prev_near_z/prev_far_z` or depth source changed).

---

## 8. Build Verification & Quest 3 On-Device Test Plan

### 8.1 Compile & Warning Verification Commands (`WIVRN_WERROR=ON`)

All three client targets (plus shader compilation via `glslangValidator`) must build with zero warnings/errors:

```bash
# 1. Linux desktop client (includes CompileGLSL for spacewarp.glsl -> spacewarp.vert / spacewarp.frag)
cmake --build build-client

# 2. Android arm64-v8a Debug (exercises Vulkan validation layer paths & asserts)
/home/yuzu/Android/Sdk/cmake/3.31.5/bin/ninja -C .cxx/Debug/176o5b2l/arm64-v8a

# 3. Android arm64-v8a RelWithDebInfo (-DNDEBUG, shipping config)
/home/yuzu/Android/Sdk/cmake/3.31.5/bin/ninja -C .cxx/RelWithDebInfo/4u1im2a3/arm64-v8a
```
*(Run host `./gradlew assembleDebug --offline` (`WiVRn-debug.apk`), `./gradlew assembleRelease --offline`, `./gradlew assembleReleaseDebuggable --offline`, or `./gradlew assembleDebugWithValidationLayer --offline` — verified in `build.gradle:177–222` — outside the sandbox to package the APK for Quest 3 sideloading via `adb install -r`.)*

### 8.2 Quest 3 On-Device Verification Checklist

1. **Startup Capability Logs (`adb logcat -s WiVRn:*`)**:
   - Verify `XR_FB_space_warp` appears under `Using OpenXR extensions:`.
   - Verify `SpaceWarp (XR_FB_space_warp) support: true (recommended WxH)` logs non-zero dimensions (record exact `W×H` in `PLAN-spacewarp.md` §6.2).
   - Verify `stream_spacewarp` logs selected `mv_format` (`R16G16B16A16Sfloat`) and `depth_format` (`D32Sfloat` or `D24UnormS8Uint`) with zero `CHECK_XR` or Vulkan validation errors (test Debug APK with `VK_LAYER_KHRONOS_validation` if enabled).
2. **OVR Metrics Tool AppSW Confirmation**:
   - Select fixed `90 Hz` (or `120 Hz`) in WiVRn Settings → Video, enable **Application SpaceWarp** (`fps_divider = 2`).
   - Confirm OVR Metrics Tool reports app submission rate `45 fps` (or `60 fps`), display refresh `90 Hz` (or `120 Hz`), and **AppSW active** (not merely ATW!).
   - Verify GPU time increase in WiVRn Stats overlay is minimal (`< 0.3 ms`).
3. **Sign & Scale Calibration (§4.6)**:
   - Perform horizontal strafe, vertical bob, and forward/backward lean at 2.0 m target while testing `adb shell setprop debug.wivrn.spacewarp_mv_flip <0|2|7|8|16|32>`.
   - Record winning `spacewarp_mv_flip` in `PLAN-spacewarp.md` §6.2.
4. **Lifecycle & Discontinuity Stress Tests**:
   - Toggle **Application SpaceWarp** OFF (`fps_divider 2→1`) and ON (`1→2`) repeatedly in-stream → clean transition to/from full refresh rate, zero flicker or crash, MV/Depth swapchains cleanly destroyed when OFF.
   - Open and close in-stream Settings/Applications menu (`is_gui_interactable()`) → menu & controller rays animate smoothly at native `90/120 Hz` (AppSW paused), and closing menu resumes AppSW cleanly on first frame (`FRAME_SKIP_BIT`) without smeared ghost frame.
   - Hold Oculus button to recenter → clean single-frame `FRAME_SKIP_BIT`, zero whole-screen streak artifact.
   - Toggle Seated/Standing posture (`height_offset` change) → clean `FRAME_SKIP_BIT`.
   - Disconnect back to Lobby and reconnect → clean teardown (`~stream_spacewarp`) and re-initialization.
   - Confirm `fps_divider == 1` has **zero regression** (no SpaceWarp swapchains allocated, `late_frame_selection` and `late_latch` behave identically to baseline).
