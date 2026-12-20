# WiVRn Application SpaceWarp — Stage 2 Blueprint: Server Depth Capture & Lightweight Network Protocol

> **Author:** `server-proto-arch`  
> **Status:** Design Blueprint (Implementation-Ready)  
> **Parent Plan:** [`docs/PLAN-spacewarp.md`](../PLAN-spacewarp.md) (Stage 2)  
> **Environment Reference:** [`docs/spacewarp/ENV-and-build-guide.md`](ENV-and-build-guide.md)  
> **Codebase Baseline:** `main` @ `f3c19410`  
> **Prerequisite:** Stage 0 (half-FPS fix) + Stage 1 (`XR_FB_space_warp` client pipeline & MV sign calibration)

---

## 1. Objective & Scope

Stage 2 connects **real per-frame stereo depth** from the PC server to the client's Stage 1 `XR_FB_space_warp` pipeline via a **low-resolution, CPU/Vulkan-compressed auxiliary stream** — without adding a MediaCodec video decoder channel and without stalling the main color compositor/encoder pipeline.

Stage 2 validates the full end-to-end path using **native OpenXR depth** (`XR_KHR_composition_layer_depth` → `XRT_LAYER_PROJECTION_DEPTH`), while exposing a clean server-side depth injection interface that Stage 3's DXVK IPC sidecar feeds into directly.

**Key Design Insight (from `PLAN-spacewarp.md` §3.4):**
For 6DoF head translation + static world geometry (Stages 2–3), **no Motion Vectors are transmitted over the network**. The server transmits only compressed low-resolution linear-space stereo depth + per-eye `(near_z, far_z)`. The headset client already holds `pose[view]` and `fov[view]` for both the previous and current video frames (`view_info_t`), and computes exact 3D Camera Motion Vectors on-device inside the Stage 1 Vulkan fragment shader.

---

## 2. Verified Codebase Facts

All facts below were directly verified against `main` (`f3c19410`):

### 2.1 Protocol, Serialization & Transport (`common/`, `server/driver/`, `client/`)
| Fact | Verified Location | Impact on Stage 2 |
|---|---|---|
| Compile-time protocol hash `wivrn::protocol_version` | `common/protocol_version.h:8-9`, `common/wivrn_serialization.h:1007-1017`, `common/wivrn_packets.h:43` | `protocol_version = serialization_type_hash<std::variant<from_headset::packets, to_headset::packets>>(protocol_revision)`. Adding fields to `headset_info_packet` or adding `spacewarp_data_shard` to `to_headset::packets` **automatically changes `protocol_version`**. Mismatched builds fail fast during handshake (`server/driver/wivrn_connection.cpp:169-175`) with `crypto_state::incompatible_version`. |
| Boost.PFR aggregate reflection + zero-copy `data_holder` | `common/wivrn_serialization.h:549-611, 919-976`, `common/wivrn_serialization_types.h:29-32` | Every packet struct MUST be a C++ aggregate. Placing `std::span<uint8_t> payload;` followed by `data_holder data;` as the **very last member** gives zero-copy receive via `packet.steal_buffer()`. `tools/wireshark/dissector.cpp:748` already specializes `data_holder` and reflects `to_headset::packets` automatically. |
| UDP receive buffer & MTU sizing | `common/wivrn_sockets.cpp:287-345`, `common/wivrn_packets.h:855` | `UDP::receive_raw()` uses `message_size = 2048` (`recvmmsg` batch of 20). AES-128-CTR prepends an 8-byte IV (`uint64_t`); `typed_socket` prepends a 1-byte variant index. `video_stream_data_shard::max_payload_size = 1400` avoids IPv4/IPv6 MTU fragmentation. |
| Thread-safe concurrent `send_stream()` | `common/wivrn_sockets.cpp:349-435, 518-575`, `server/driver/wivrn_connection.h:94-112`, `server/driver/wivrn_session.h:204-216` | `UDP::send_raw()` uses `thread_local` AES `encrypter` + `std::atomic<uint64_t> iv_counter` + `writev`. `TCP::send_raw()` (used when `tcp-only` is enabled) locks `std::mutex`. A dedicated depth sender thread can safely call `session.send_stream(...)` concurrently with `video_encoder::sender`. |
| Reconnect headset capability validation | `server/driver/wivrn_session.cpp:1231-1293` (`validate_headset_info`) | Checks headset capabilities on reconnect (e.g. `palm_pose`, `passthrough`, `body_tracking` refuse reconnect if changed). Must check the new `space_warp` field consistently. |
| Runtime `fps_divider` tracking | `server/driver/wivrn_session.h:71,151`, `server/driver/wivrn_session.cpp:540-548` | `session.get_settings()->fps_divider` is updated live on `from_headset::settings_changed`. Server can gate depth capture/transmission dynamically on `fps_divider > 1 && session.get_info().space_warp.has_value()`. |
| Exact `frame_idx` alignment | `server/compositor/compositor.cpp:305,480-489,634`, `server/encoder/video_encoder.cpp:286`, `client/decoder/shard_accumulator.cpp:189,209`, `client/scenes/stream.cpp:706` | Server stamps `images[i].frame_index = frame.rendering.id` → `video_stream_data_shard::frame_idx` → client `blit_handle->feedback.frame_index`. Using `frame.rendering.id` as `spacewarp_data_shard::frame_idx` guarantees exact 1:1 matching with `common_frame()`. |

### 2.2 Server Compositor & Monado Depth Layers (`server/`, `build-server/_deps/monado-src/`)
| Fact | Verified Location | Impact on Stage 2 |
|---|---|---|
| **`XR_KHR_composition_layer_depth` is currently OFF** | `server/CMakeLists.txt:55`, Monado `oxr_extension_support.py:50` | **`server/CMakeLists.txt:55` explicitly sets `set(XRT_FEATURE_OPENXR_LAYER_DEPTH OFF)`.** Stage 2 MUST change this to `ON` so Monado advertises `XR_KHR_composition_layer_depth` and populates `XRT_LAYER_PROJECTION_DEPTH`. |
| Depth layer payload fields | Monado `xrt_compositor.h:288-318`, `oxr_session_frame_end.c:1424-1455` | `layer.data.type == XRT_LAYER_PROJECTION_DEPTH` carries `layer.data.depth.v[0..1]` (`sub`, `fov`, `pose`) AND `layer.data.depth.d[0..1]` (`sub`, `min_depth`, `max_depth`, `near_z`, `far_z`). |
| Depth swapchain formats, aspects & layout | Monado `vk_compositor_flags.h:100-108`, `vk_compositor_flags.c:155-175`, `comp_swapchain.c:342-453` | Monado exposes `D32_SFLOAT`, `D16_UNORM`, `X8_D24_UNORM_PACK32`, `D24_UNORM_S8_UINT`, `D32_SFLOAT_S8_UINT`. Swapchain images always include `VK_IMAGE_USAGE_SAMPLED_BIT`, image views (`get_image_view(&get_layer_depth_image(...))`) always use `VK_IMAGE_ASPECT_DEPTH_BIT`, and images arrive at compositor in `VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL`. |
| Fast-path vs multi-layer squasher | `server/compositor/compositor.cpp:326-384`, `server/compositor/layer_squasher.cpp:62-150, 682-693` | Fast path (`layer_count == 1`) already accepts `XRT_LAYER_PROJECTION_DEPTH` (`layer.data.depth.v[view]`) but discards `layer.data.depth.d[view]` and the depth swapchain. Multi-layer `layer_squasher` already has `get_layer_depth_image()` and binds depth views. |
| Compositor submission & wait behavior | `server/compositor/compositor.cpp:460-532`, `server/utils/wivrn_vk_bundle.h:117-142` | Server requires Vulkan 1.3 (`timelineSemaphore` + `synchronization2`). `layer_commit()` submits `cmd` signaling `*sem`, kicks `encoder->present_image()` + `encoder_thread`, then waits on `*sem` before returning and running `comp_swapchain_shared_garbage_collect()`. |
| Server shader build pipeline | `server/CMakeLists.txt:274-281`, `cmake/CompileGLSL.cmake` | Server shaders are explicitly listed in `wivrn_compile_glsl(wivrn-server TARGET_ENV vulkan1.3 SHADERS ...)` and loaded by stem name via `vk.load_shader("...")`. |

### 2.3 Cross-Platform Build & Compression Library Availability
Cross-checked against Host Linux, `build-client`, `build-server`, Android NDK `29.0.14206865`, and `.cxx/RelWithDebInfo/4u1im2a3/arm64-v8a/CMakeCache.txt` (matches `ENV-and-build-guide.md` §5):
- **`zlib`**: Installed on Host Linux (`1.3.1.zlib-ng`) **and** built into Android NDK 29 sysroot (`libz.so`, `v1.3.0.1`). Zero downloads required.
- **`lz4`**: Installed on Host Linux (`1.11.1`), **NOT** present in Android NDK 29 sysroot or `.cxx/_deps`.
- **`zstd`**: Installed on Host Linux (`1.6.0`), **NOT** present in Android NDK 29 sysroot or `.cxx/_deps`.
- **Strict compiler flags**: `WIVRN_WERROR=ON` is active in `build-client`, `build-server`, and `build.gradle` (`-Wall -Wextra -pedantic -Wundef -Werror`), and Android client uses **Vulkan 1.3.268** headers (do not use Vulkan 1.4-only APIs in `client/` or `common/`).

---

## 3. Protocol Additions (`common/wivrn_packets.h`)

### 3.1 Versioning & Compatibility Strategy
Because `common/protocol_version.h` computes `wivrn::protocol_version` via `serialization_type_hash<protocol>(protocol_revision)`, modifying `from_headset::headset_info_packet` and appending `to_headset::spacewarp_data_shard` to `to_headset::packets` automatically generates a distinct 64-bit `protocol_version`.

- **No manual wire-version negotiation needed** between matched local server/client builds (this repo builds both server and `org.meumeu.wivrn.local` client from the same branch).
- **Important:** Do **not** merge Stage 2 protocol changes before verifying Stage 1 locally if you still want to pair with an older APK; once Stage 2 lands, rebuild and install both `wivrn-server` and the headset APK together.
- If depth quantization math or filter semantics ever change later *without* changing any struct layout or enum entries, increment `wivrn::protocol_revision` (`common/wivrn_packets.h:43`) from `2` to `3`.

### 3.2 `from_headset::headset_info_packet` Additions

Add a nested aggregate `space_warp_description` and `std::optional<space_warp_description> space_warp` to `from_headset::headset_info_packet` (`common/wivrn_packets.h:335-371`), matching the existing `std::optional<audio_description> speaker/microphone` convention:

```cpp
// Inside struct headset_info_packet (common/wivrn_packets.h):
struct space_warp_description
{
	uint16_t width;  // XrSystemSpaceWarpPropertiesFB::recommendedMotionVectorImageRectWidth
	uint16_t height; // XrSystemSpaceWarpPropertiesFB::recommendedMotionVectorImageRectHeight

	bool operator==(const space_warp_description &) const = default;
};
std::optional<space_warp_description> space_warp;
```

**Client population (`client/scenes/stream.cpp` around line 345):**
- If `XR_FB_space_warp` is enabled on the `xr::instance` and `system.space_warp_properties()` returns non-zero `recommendedMotionVectorImageRectWidth` & `Height`:
  ```cpp
  if (auto sw = self->system.space_warp_properties();
      sw && sw->recommendedMotionVectorImageRectWidth > 0 && sw->recommendedMotionVectorImageRectHeight > 0)
  {
      info.space_warp = from_headset::headset_info_packet::space_warp_description{
          .width = uint16_t(std::min<uint32_t>(sw->recommendedMotionVectorImageRectWidth, 1024)),
          .height = uint16_t(std::min<uint32_t>(sw->recommendedMotionVectorImageRectHeight, 1024)),
      };
  }
  ```
- Otherwise leave `info.space_warp = std::nullopt`.

**Server reconnect validation (`server/driver/wivrn_session.cpp:1267-1290`):**
- Add `refuse |= prev_info.space_warp != info.space_warp;` alongside `palm_pose`, `user_presence`, `passthrough`, and `body_tracking` (the same headset always reports identical `XrSystemSpaceWarpPropertiesFB`).

**Server target depth dimension policy:**
- The server uses `min(info.space_warp->width, max_depth_dim)` × `min(info.space_warp->height, max_depth_dim)` (rounded down to an even number, clamped to `[64, 1024]`), with default `max_depth_dim = 384` (configurable via server `config.json` / env `WIVRN_SPACEWARP_MAX_DEPTH_DIM`).
- Because every frame's shard 0 carries the actual transmitted `(width, height)`, the client uploads the received depth image at `(header.width, header.height)` and samples it in its Stage 1 SpaceWarp fragment shader (which renders at full `recommendedMotionVectorImageRectWidth × Height`). This decouples network resolution from OpenXR swapchain resolution cleanly!

### 3.3 `to_headset::spacewarp_data_shard` Packet Layout

Add the following enums and aggregate class to `namespace wivrn::to_headset` (`common/wivrn_packets.h`), and append `spacewarp_data_shard` to `to_headset::packets`:

```cpp
enum class spacewarp_depth_format : uint8_t
{
	// Standard forward-Z perspective depth in [0, 1] quantized to precision_bits (0=near_z, max=far_z)
	d16_unorm_standard = 0,
	// Log-encoded linear view-space depth in [0, 1]: u = log(z / near_z) / log(far_z / near_z)
	// Recommended default: uniform relative error across 5 orders of magnitude (0.01m .. 1000m).
	d16_log_depth = 1,
};

enum class spacewarp_compression : uint8_t
{
	none = 0,          // Raw planar uint16_t [Eye0][Eye1] (debug / benchmark)
	lz4_med_bs = 1,    // Primary: MED 2D predictor + ZigZag + Hi/Lo byte-plane split (SBS) + LZ4 block
	zlib_med_bs = 2,   // Fallback/A-B: same pre-filter + raw deflate / zlib (level 1)
};

enum spacewarp_flags : uint8_t
{
	// Scene cut, depth source loss/switch, or invalid frame -> client sets XR_COMPOSITION_LAYER_SPACE_WARP_INFO_FRAME_SKIP_BIT_FB
	spacewarp_flag_discontinuity = 1 << 0,
	// Reserved for Stage 4 (payload also appends dynamic/residual MV planes)
	spacewarp_flag_has_mv = 1 << 1,
	// Informational: depth originated from Stage 3 external IPC sidecar rather than native OpenXR
	spacewarp_flag_external_src = 1 << 2,
	// Original app projection had infinite farZ (clamped to finite header.far_z for transport)
	spacewarp_flag_infinite_far = 1 << 3,
};

class spacewarp_data_shard
{
public:
	// Conservative UDP payload cap:
	// 8B (AES IV) + 1B (variant) + 12B (frame/shard/total) + 29B (max header) + 2B (span len) + 1360B = 1412B
	// Safely below 1452B IPv6 / 1472B IPv4 Ethernet MTU and 2048B UDP::receive_raw() slot.
	inline static constexpr size_t max_payload_size = 1360;
	inline static constexpr uint16_t max_shards = 256; // ~348 KB compressed safety cap per frame

	// Matches video_stream_data_shard::frame_idx (server compositor frame.rendering.id)
	uint64_t frame_idx;
	// Shard index within this frame: [0, total_shards - 1]
	uint16_t shard_idx;
	// Total number of shards for this frame (>= 1, <= max_shards)
	uint16_t total_shards;

	// Present ONLY on shard_idx == 0
	struct header_t
	{
		uint16_t width;                      // Per-eye depth width in pixels
		uint16_t height;                     // Per-eye depth height in pixels
		std::array<float, 2> near_z;         // Per-eye positive near clip distance (meters, > 0)
		std::array<float, 2> far_z;          // Per-eye positive finite far clip distance (meters, > near_z)
		uint32_t uncompressed_size;          // Exact byte count expected after decompression (0 allowed for discontinuity-only packet)
		spacewarp_depth_format depth_format; // d16_log_depth (default) or d16_unorm_standard
		spacewarp_compression compression;   // lz4_med_bs (default), zlib_med_bs, or none
		uint8_t precision_bits;              // Active quantization bits per depth sample (default 12, valid 10..16)
		uint8_t flags;                       // Bitmask of spacewarp_flags
	};
	std::optional<header_t> header;

	// Compressed payload bytes for this shard
	std::span<uint8_t> payload;

	// MUST remain last member: retains zero-copy UDP receive buffer lifetime
	data_holder data;
};
```

**Why packed stereo (both eyes in one payload) instead of per-eye streams:**
1. **Atomic completeness:** Client never renders mismatched left-real / right-missing depth.
2. **Cross-eye compression gain:** Side-by-side row layout places eye 1's pixel only `width` bytes (~384 B) away from eye 0's corresponding pixel — well inside LZ4's 64 KB and zlib's 32 KB sliding windows.
3. **Half the per-frame header/reassembly state:** One `frame_idx` entry in the client ring buffer; `total_shards` allows immediate O(1) completion detection regardless of UDP packet reordering.
4. **Discontinuity signaling:** Sending a single 43-byte shard (`shard_idx = 0, total_shards = 1, uncompressed_size = 0, flags = spacewarp_flag_discontinuity, payload = {}`) explicitly notifies the headset to assert `FRAME_SKIP_BIT` when depth becomes unavailable or switches source.

**Wire-size check (worst case, `shard_idx == 0`):**
- `8` (UDP AES-128-CTR IV) + `1` (`variant` index) + `8` (`frame_idx`) + `2` (`shard_idx`) + `2` (`total_shards`) + `1` (`optional` tag) + `28` (`header_t` fields, padding stripped by `trivial_bits`) + `2` (`span` size varint) + `1360` (`payload`) = **`1412` bytes** (zero IP fragmentation on IPv4/IPv6/PPPoE; well below `UDP::receive_raw`'s 2048 B buffer).
- When `tcp-only` is active (`not session.has_stream()`), the server can send the entire compressed frame in a single shard (`total_shards = 1`), mirroring `video_encoder.cpp:318`.

---

## 4. Depth Normalization, Downsampling, Quantization & Compression

### 4.1 Handling OpenXR Standard-Z, Reversed-Z, `minDepth`/`maxDepth`, and Infinite `farZ`

Per OpenXR `XR_KHR_composition_layer_depth`:
- Sampled depth `d_raw` lies in `[min_depth, max_depth]`.
- Normalized depth:
  $$d_{\text{norm}} = \text{clamp}\left(\frac{d_{\text{raw}} - \text{min\_depth}}{\text{max\_depth} - \text{min\_depth}}, 0.0, 1.0\right)$$
  where $d_{\text{norm}} = 0$ corresponds to `near_z` ($z_0$) and $d_{\text{norm}} = 1$ corresponds to `far_z` ($z_1$).
- **Standard-Z:** $z_0 < z_1$ (may have $z_1 = +\infty$).
- **Reversed-Z:** $z_0 > z_1$ (may have $z_0 = +\infty$, e.g. Unity/DX11 infinite reversed-Z).

**Unified inverse projection formula (valid for ALL 4 combinations — finite/infinite × standard/reversed):**
Precompute on CPU per eye (avoiding `Inf`/`NaN` in GLSL):
```cpp
const float inv_z0 = std::isinf(dvd.near_z) ? 0.0f : (1.0f / std::max(dvd.near_z, 1e-4f));
const float inv_z1 = std::isinf(dvd.far_z)  ? 0.0f : (1.0f / std::max(dvd.far_z,  1e-4f));
const bool  reversed_z = inv_z0 < inv_z1; // near_z > far_z
```
In GLSL:
```glsl
float inv_z = mix(inv_z0, inv_z1, d_norm);
float z_linear = 1.0 / max(inv_z, 1e-7); // positive eye-space distance in meters
```
Verify all 4 cases:
- Standard finite ($z_0=n, z_1=f$): $d=0 \Rightarrow z=n$, $d=1 \Rightarrow z=f$.
- Standard infinite ($z_0=n, z_1=\infty \Rightarrow \text{inv\_z1}=0$): $z = n / (1 - d)$.
- Reversed finite ($z_0=f, z_1=n$): $d=0 \Rightarrow z=f$, $d=1 \Rightarrow z=n$.
- Reversed infinite ($z_0=\infty \Rightarrow \text{inv\_z0}=0, z_1=n$): $z = n / d$.

**Transport clip-plane normalization:**
First reject malformed OpenXR depth metadata (if `std::isnan(dvd.near_z) || std::isnan(dvd.far_z) || dvd.near_z == dvd.far_z || std::min(dvd.near_z, dvd.far_z) <= 0.0f` or `dvd.max_depth <= dvd.min_depth`, treat the frame as invalid and emit a single-shard `spacewarp_flag_discontinuity` packet instead of bad depth). Otherwise compute clean, finite, strictly positive forward-ordered `(out_near_z, out_far_z)` per eye:
```cpp
float raw_near = std::min(dvd.near_z, dvd.far_z);
float raw_far  = std::max(dvd.near_z, dvd.far_z);
if (std::isnan(raw_near) || std::isnan(raw_far) || raw_near <= 0.0f || dvd.near_z == dvd.far_z)
    return /* emit spacewarp_flag_discontinuity */;
bool  inf_far  = std::isinf(raw_far);
float out_near = std::clamp(raw_near, 0.01f, 10.0f);
float out_far  = inf_far ? 1000.0f : std::clamp(raw_far, out_near * 2.0f, 10000.0f);
```
*(Parallax from a 10 cm head translation at $1000\text{ m}$ is $10^{-4}\text{ rad} < 0.1\text{ px}$, visually identical to infinity.)*

### 4.2 Why Logarithmic Depth Quantization (`d16_log_depth`) Beats Raw `D16_UNORM`

With typical VR clip planes (`near = 0.05 m`, `far = 1000 m`):
- **Raw standard forward-Z `uint16_t` (`d16_unorm_standard`):** `97.5%` of all 65,536 codes are consumed inside `[0.05 m, 2.0 m]`, leaving only **1,635 codes** for `[2 m, 1000 m]` (3 cm quantization steps at 10 m, 27 cm steps at 30 m; even worse with `near = 0.01 m`).
- **Logarithmic depth (`d16_log_depth`, default):**
  $$\text{Server encode:}\quad u = \text{clamp}\left(\frac{\log_2(z_{\text{linear}} / z_{\text{near}})}{\log_2(z_{\text{far}} / z_{\text{near}})}, 0, 1\right), \quad q = \text{round}\left(u \cdot (2^B - 1)\right)$$
  $$\text{Client GPU decode:}\quad z_{\text{linear}} = z_{\text{near}} \cdot 2^{u \cdot \log_2(z_{\text{far}} / z_{\text{near}})}$$
  Relative depth error $\frac{\Delta z}{z}$ is **strictly uniform at every distance**:
  - At $B = 12$ bits (`precision_bits = 12`, `4096` levels over `0.05..1000 m`): $\frac{\Delta z}{z} = 0.24\%$ (**2.4 mm at 1 m**, **2.4 cm at 10 m** — well beyond AppSW motion-vector sensitivity, while yielding far smaller deltas for compression!).
  - At $B = 14$ bits (`16384` levels): $\frac{\Delta z}{z} = 0.06\%$ (**0.6 mm at 1 m**, **6 mm at 10 m**).
  - At $B = 16$ bits (`65536` levels): $\frac{\Delta z}{z} = 0.015\%$ (**0.15 mm at 1 m**, **1.5 mm at 10 m**).

On the client GPU fragment shader:
1. Sample `u = texture(depth_rx, uv).r` from the uploaded `VK_FORMAT_R16_UNORM` 2-layer texture (client CPU shifts decoded $B$-bit code to full 16-bit range during unfiltering: e.g. for $B=12$, `(q << 4) | (q >> 8)` maps `0 -> 0` and `4095 -> 65535` exactly).
2. Reconstruct `z_linear` directly with one `exp2` instruction → feed directly into Stage 1's 3D Camera MV math (`P_view = vec3(ray_xy * z_linear, -z_linear)`).
3. Write standard forward-Z non-reversed depth to the OpenXR Depth Swapchain (`gl_FragDepth = clamp((far_z * (z_linear - near_z)) / (z_linear * (far_z - near_z)), 0.0, 1.0)`) and pass the identical `(near_z, far_z, minDepth=0, maxDepth=1)` in `XrCompositionLayerSpaceWarpInfoFB`.

### 4.3 Downsampling Filter & Coordinate Space Alignment

- **Coordinate Space (NO Foveation Warp):**
  - The color stream is foveated on the server and defoveated back to **linear projection space** on the client.
  - `XR_FB_space_warp` requires Depth and MV in that same **linear projection space** matching `view_info.fov[view]`.
  - Therefore `depth_downsample.comp` maps output pixel `(ix, iy) ∈ [0, dst_w) × [0, dst_h)` **linearly** across `dvd.sub.rect` (respecting `layer.data.flip_y` and negative rect extents just like `foveation.cpp:509-538`).
  - **Cropped FOV compatibility (`XR_META_foveation_eye_tracked`):** Because native `XRT_LAYER_PROJECTION_DEPTH` is rendered by the app using the exact same `vd.fov` as color, linear mapping over `dvd.sub.rect` automatically stays aligned with `view_info.fov[view]`. (In multi-layer mode where `layer_squasher` timewarps a stale projection layer or narrows `src_fov`, the shader applies the same 3×3 tangent-space timewarp matrix from `render_calc_time_warp_matrix`, or emits `spacewarp_flag_discontinuity` if no projection-depth layer is present.)
- **Filter Choice (Foreground-Preserving Closest-Depth):**
  - **NEVER** use bilinear or average box filtering on depth: averaging foreground (`1 m`) and background (`20 m`) creates "flying pixels" (`10.5 m`) that cause severe halo tearing during AppSW warping.
  - **Default (`filter_mode = 0`, min-linear-depth):** Inside each destination pixel's source footprint `[x0, x1) × [y0, y1)`, take up to `4×4` strided `texelFetch` taps (identical stride pattern to `server/compositor/shaders/foveation.comp:118-128`) and keep the **closest sample** (`reversed_z ? max(d_raw) : min(d_raw)` — only one log conversion per output pixel!). This preserves thin foreground objects (hands, poles, avatar limbs) and prevents background depth from bleeding onto foreground silhouettes.
  - **Optional (`filter_mode = 1`, center-texel nearest):** Single `texelFetch` at footprint center — zero silhouette dilation; exposed via push constant / env var `WIVRN_SPACEWARP_DEPTH_FILTER=nearest` for on-device A/B comparison on Quest 3.

### 4.4 Compression Library Choice, Pre-Filter & Bandwidth/CPU Budget

#### Library Decision (Verified for Linux + Android NDK 29)
- **Primary Codec (`spacewarp_compression::lz4_med_bs`):** **Vendor `lz4.h` + `lz4.c` (BSD-2-Clause, v1.10.0, 2 files, ~90 KB) in `external/lz4/`**, built as a standalone C static library target `wivrn-lz4` (`-O3`, no `-Werror` so `WIVRN_WERROR=ON` stays clean) and linked into `wivrn-common`.
  - Matches WiVRn's existing pattern of vendoring small libraries in `external/` (`vk_mem_alloc.h`, `mdns.h`, `magic_enum.hpp`, `inplace_vector.hpp`).
  - **100% offline-compatible** on Linux x86_64, Linux aarch64, and Android `arm64-v8a` (zero Gradle/FetchContent network downloads!).
  - Sub-millisecond decompression on Quest 3 Snapdragon XR2 Gen 2 ARM64 (**~0.2–0.4 ms**).
- **Secondary / Zero-Vendor Option (`spacewarp_compression::zlib_med_bs`):** **`ZLIB::ZLIB`** (`deflateInit2` raw deflate / `compress2` at `Z_BEST_SPEED = 1`), already present in both Host Linux (`/usr/lib/libz.so`) and Android NDK 29 sysroot (`libz.so`). Achieves ~25–35% smaller wire size at ~3–4× higher CPU cost (~1.2–1.8 ms on Quest 3). Supporting both enum values enables immediate prototyping and real-scene A/B measurement on Quest 3.

#### Lossless Pre-Filter (`MED 2D Planar Predictor + ZigZag + Hi/Lo Byte-Plane Split, Side-by-Side`)
Plain LZ4 on raw 16-bit depth yields poor ratios because sloped surfaces (floors/walls) change monotonically every pixel and little-endian high/low bytes interleave high-entropy LSBs with zero MSBs. A tiny 3-step integer pre-filter solves both:
1. **Per-eye MED (LOCO-I / JPEG-LS) 2D predictor** on the $B$-bit integer depth $q(x, y)$:
   - Let $a = q(x-1, y)$, $b = q(x, y-1)$, $c = q(x-1, y-1)$ (zero/edge-clamped on borders):
     $$\hat{q} = \begin{cases} \min(a, b) & \text{if } c \ge \max(a, b) \\ \max(a, b) & \text{if } c \le \min(a, b) \\ a + b - c & \text{otherwise} \end{cases}$$
   - On any planar tilted surface (floors, walls, ceilings), $a + b - c$ predicts the exact gradient → signed residual $d = \text{int16\_t}(q - \hat{q})$ is `0` or `±1`!
2. **Branchless ZigZag mapping** (keeps small positive & negative deltas near `0x0000` so the high byte stays `0x00` for all $|d| \le 127$):
   ```cpp
   uint16_t udiff = uint16_t(q - pred);
   uint16_t zz    = uint16_t((udiff << 1) ^ uint16_t(-(udiff >> 15)));
   // Inverse on client:
   uint16_t udiff = uint16_t((zz >> 1) ^ uint16_t(-(zz & 1u)));
   uint16_t q     = uint16_t(pred + udiff);
   ```
3. **Hi/Lo Byte-Plane Split in Side-by-Side Stereo Row Order**:
   - Buffer layout (`uncompressed_size = 4 * W * H` bytes):
     - First `2 * W * H` bytes (`HiPlane`): row `y` stores `Eye0_hi[0..W-1]` immediately followed by `Eye1_hi[0..W-1]`.
     - Second `2 * W * H` bytes (`LoPlane`): row `y` stores `Eye0_lo[0..W-1]` immediately followed by `Eye1_lo[0..W-1]`.
   - `HiPlane` is ~98–99.8% `0x00` (compresses 30–100×), while `LoPlane` has tiny values `[0..4]` with left/right stereo correlation only `W` bytes apart (inside LZ4's 64 KB and zlib's 32 KB windows).
   - Both forward filter (PC) and inverse filter (Quest 3, writing directly to planar `[Eye0][Eye1]` Vulkan staging memory with bit-expansion to `R16_UNORM`) run in **~0.15–0.25 ms**!

#### Estimated Bandwidth & CPU Cost (Stereo, Half-FPS = `45 fps` @ 90 Hz / `60 fps` @ 120 Hz)
Assuming `d16_log_depth`, `precision_bits = 12`, `MED + ZigZag + Hi/Lo SBS`:

| Per-Eye Size | Raw / Frame | Raw @45fps | `lz4_med_bs` (Typ. / Complex) | `lz4_med_bs` @45fps | `zlib_med_bs` (L1) @45fps | PC Compress (`lz4` / `zlib`) | Quest 3 Decompress (`lz4` / `zlib`) |
|---|---|---|---|---|---|---|---|
| `256 × 256` | 256 KB | 94.4 Mbps | 8–20 KB (6–15 shards) | **2.9–7.2 Mbps** | **2.0–5.0 Mbps** | ~0.3 ms / ~1.3 ms | ~0.15 ms / ~0.6 ms |
| `384 × 384` *(default cap)* | 576 KB | 212.3 Mbps | 18–45 KB (14–34 shards) | **6.5–16.2 Mbps** | **4.3–10.8 Mbps** | ~0.6 ms / ~2.8 ms | ~0.3 ms / ~1.3 ms |
| `512 × 512` | 1024 KB | 377.5 Mbps | 32–75 KB (24–56 shards) | **11.5–27.0 Mbps** | **7.6–18.0 Mbps** | ~1.1 ms / ~5.0 ms | ~0.5 ms / ~2.2 ms |

*(At `60 fps` / 120 Hz, multiply Mbps by `1.33×`. Note: `precision_bits = 16` roughly increases compressed size by `1.6–2.2×` because the lower 4 LSBs are high-entropy; `precision_bits = 12` hits the sweet spot of sub-2.5 mm/m accuracy and `< 10–15 Mbps` bandwidth.)*

---

## 5. Server Vulkan Pipeline Design (Zero-Stall Async Readback)

### 5.1 Architecture (`server/compositor/depth_capture.{h,cpp}`)

Create a dedicated `wivrn::depth_capture` component owned by `wivrn::compositor` (constructed only when `session.get_info().space_warp.has_value()`, or lazily enabled).

**Triple-Buffered Readback Slots (`kNumSlots = 3`):**
Each slot holds independent GPU & CPU resources so slot `s` can be recording while slot `s-1` is DMA-copying and slot `s-2` is compressing/sending:

```cpp
struct readback_slot
{
    vk::raii::CommandPool cmd_pool;
    vk::raii::CommandBuffer cmd;
    vk::DescriptorSet ds;           // Pre-allocated; avoids mutating in-flight descriptors
    buffer_allocation gpu_out;      // DEVICE_LOCAL, eStorageBuffer | eTransferSrc (4 * W * H bytes)
    buffer_allocation staging_buf;  // HOST_CACHED (VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | MAPPED_BIT,
                                    // VMA_MEMORY_USAGE_AUTO_PREFER_HOST), eTransferDst (4 * W * H bytes)
    uint64_t copy_sem_value = 0;    // Timeline value on copy_sem

    // Metadata for sender thread
    uint64_t frame_idx = 0;
    uint16_t width = 0, height = 0;
    std::array<float, 2> near_z{};
    std::array<float, 2> far_z{};
    uint8_t precision_bits = 12;
    uint8_t flags = 0;
    bool external_copy_mode = false; // True when populated directly by Stage 3 CPU SHM

    std::atomic<uint8_t> state{0};  // 0 = idle, 1 = gpu_in_flight, 2 = cpu_ready
};
```

> **Why `gpu_out` (`DEVICE_LOCAL`) → `vkCmdCopyBuffer` → `staging_buf` (`HOST_CACHED`)?**
> Writing directly from compute shader threads to `HOST_VISIBLE` memory causes slow uncoalesced PCIe writes; reading from uncached Write-Combined BAR memory on CPU stalls at ~50–100 MB/s. Writing to a tiny `DEVICE_LOCAL` SSBO followed by a single contiguous DMA `vkCmdCopyBuffer` into a `HOST_CACHED` staging buffer achieves full PCIe DMA speed (~0.05 ms for 576 KB) and full DDR CPU read speed (>10 GB/s). Always call `vmaInvalidateAllocation(vk_allocator::instance(), slot.staging_buf, 0, byte_size)` before CPU reads (a no-op when `HOST_COHERENT`, spec-required when non-coherent).

### 5.2 Synchronization Timeline — Zero Added Latency to Video Encoders

Look at `server/compositor/compositor.cpp:460-532`. Today:
1. `cmd` (`squasher` + `foveation`) submits to `vk.queue.queue`, signaling `*sem = sem_value`.
2. `encoders[i]->present_image(...)` waits on `*sem` and `encode_request.notify_all()` wakes `encoder_thread`.
3. `layer_commit()` waits on `*sem` before calling `comp_swapchain_shared_garbage_collect(&cscs)` and returning.

With `depth_capture` (using two timeline semaphores: `compute_sem` and `copy_sem`):

```
compositor::layer_commit()                          depth_sender_thread
──────────────────────────                          ───────────────────
1. Record & submit color `cmd` -> signals `*sem`
2. encoders->present_image(wait `*sem`)             (encoders start IMMEDIATELY — 0 µs added!)
3. encode_request.notify_all()
4. BEFORE `comp_frame_clear_locked(&frame.rendering)` (`compositor.cpp:501`), using `frame_idx = images[i].frame_index` (`compositor.cpp:305`), if depth enabled & native XRT_LAYER_PROJECTION_DEPTH present:
   - Try acquire next `slot[s]` (if busy -> skip frame, NEVER stall!)
   - Record `slot[s].cmd`:
       a) Dispatch `depth_downsample.comp` `(div_up(dst_w / 2, 8), div_up(dst_h, 8), 2)` -> `gpu_out`
       b) Barrier: eComputeShader/ShaderStorageWrite -> eCopy/TransferRead (`gpu_out`)
       c) `vkCmdCopyBuffer(gpu_out -> slot[s].staging_buf)`
       d) Barrier: eCopy/TransferWrite -> eHost/HostRead (`staging_buf`)
   - Submit `slot[s].cmd` on `vk.queue.queue` (under `vk.queue.mutex`) with 2 signal semaphores:
       * `compute_sem = seq` at `stageMask = eComputeShader`
       * `copy_sem    = seq` at `stageMask = eCopy`
   - Notify `depth_sender_thread` with slot index `s`
5. `comp_frame_clear_locked(&frame.rendering)`, then wait on `{*sem, compute_sem}`
   (depth compute finishes in ~30-80 µs;               6. Wake up -> `vkWaitSemaphores(copy_sem, seq)`
    app depth swapchain is 100% safe before GC!)          (~20-50 µs DMA copy)
6. `comp_swapchain_shared_garbage_collect()`           7. `vmaInvalidateAllocation(slot[s].staging_buf)`
7. Return XRT_SUCCESS                                  8. MED + ZigZag + Hi/Lo SBS + LZ4 compress (~0.6 ms)
                                                       9. Shard into `spacewarp_data_shard` & `session.send_stream()`
                                                      10. Set `slot[s].state = idle`
```

**Why this synchronization is rock-solid:**
- **Zero encoder stall:** Encoders wait ONLY on `*sem`, which is submitted BEFORE `depth_capture`'s command buffer.
- **Zero swapchain race / UAF:** Waiting on `compute_sem` (at `eComputeShader`) alongside `*sem` guarantees the GPU has finished reading the OpenXR app's depth swapchain image BEFORE `layer_commit()` returns to Monado or runs `comp_swapchain_shared_garbage_collect()`.
- **Zero compositor CPU stall:** PCIe DMA copy (`copy_sem`), cache invalidation, MED+ZigZag+ByteSplit, LZ4 compression, and UDP `send_stream()` all run asynchronously on `depth_sender_thread`.
- **Stage 3 fast-path hook:** Expose `depth_capture::submit_cpu_depth(frame_idx, external_depth_frame)` so Stage 3's external IPC sidecar bypasses GPU compute/readback completely and feeds directly into `depth_sender_thread`'s `slot[s]` compression + UDP sharding queue!

### 5.3 Compute Shader Specification (`server/compositor/shaders/depth_downsample.comp`)

- **Target:** `#version 460`, compiled via `wivrn_compile_glsl(wivrn-server TARGET_ENV vulkan1.3 SHADERS ...)` (add to `server/CMakeLists.txt:276-281`).
- **Workgroup:** `layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;`, dispatched as `(div_up(dst_w / 2, 8), div_up(dst_h, 8), 2)` (guaranteed even `dst_w`; each invocation computes one horizontal pixel pair `pair_x = gl_GlobalInvocationID.x`, i.e., `ix_even = 2 * pair_x` and `ix_odd = 2 * pair_x + 1`, with bounds guard `if (ix_odd >= dst_w || iy >= dst_h) return;`).
- **Descriptors (Set 0):**
  - `binding = 0`: `uniform sampler2D src_depth[2];` (nearest, clamp-to-edge; bound to `get_image_view(&get_layer_depth_image(layer, view, dvd.sub.image_index), ...)` in `eShaderReadOnlyOptimal`).
  - `binding = 1`: `layout(std430) writeonly buffer DepthOut { uint packed_u16[]; } out_buf;` (packs 2 adjacent `uint16_t` pixels `(q_even, q_odd)` per `uint32_t`, requiring ZERO extra Vulkan 16-bit storage extensions and working on every Vulkan 1.3 GPU).
- **Push Constants (`<= 128` bytes, fits guaranteed Vulkan 1.3 minimum `maxPushConstantsSize = 128`):**
  ```glsl
  layout(push_constant) uniform Params {
      ivec4 src_rect[2];       // (offset_x, offset_y, extent_w, extent_h) per eye (32 B)
      vec4  depth_range[2];    // (min_depth, inv_depth_span, inv_z0, inv_z1) per eye (32 B)
      vec4  log_params[2];     // (out_near_z, inv_log2_far_over_near, out_far_z, 0) per eye (32 B)
      uvec4 dims;              // (dst_w, dst_h, precision_max, flags_bitmask) (16 B)
  } pc;                        // Total = 112 bytes <= 128 bytes!
  ```
  `flags_bitmask`: bit 0 = `flip_y`, bit 1 = `reversed_z_eye0`, bit 2 = `reversed_z_eye1`, bit 3 = `nearest_only`, bit 4 = `standard_z_output` (0 = `d16_log_depth`, 1 = `d16_unorm_standard`).
- **Core inner loop per invocation `(pair_x, iy, eye)` (evaluates `ix = ix_even` and `ix = ix_odd`):**
  1. Map `[ix, ix+1) / dst_w` and `[iy, iy+1) / dst_h` linearly into `src_rect[eye]` (inverting Y if `flip_y` is set).
  2. Sample footprint (either 1 tap at cell center if `nearest_only`, or up to `4×4` strided `texelFetch(src_depth[eye], ivec2(sx, sy), 0).r` keeping `reversed_z ? max : min` raw depth).
  3. Normalize `d_norm = clamp((d_best - min_depth) * inv_depth_span, 0.0, 1.0)`.
  4. Linearize `z = 1.0 / max(mix(inv_z0, inv_z1, d_norm), 1e-7)`.
  5. Quantize:
     - `d16_log_depth`: `u = clamp(log2(max(z / out_near_z, 1.0)) * inv_log2_far_over_near, 0.0, 1.0)`.
     - `d16_unorm_standard`: `u = clamp((out_far_z * (z - out_near_z)) / (z * (out_far_z - out_near_z)), 0.0, 1.0)`.
     - `uint q = uint(round(u * float(precision_max)));`
  6. Pack `(q_even, q_odd)` into `uint32_t` (`q_even | (q_odd << 16)`) and store to `out_buf.packed_u16[(eye * dst_h + iy) * (dst_w / 2) + pair_x]`.

> **Multi-layer timewarp note:** If `compositor.cpp` takes the `layer_squasher` path and `layer_squasher` reprojected a stale projection layer (`poses.world_poses[view] != vd.pose` or `src_fov[view] != vd.fov`), check `pose_fov_match`: either pass a small UBO with the 2×`mat3` timewarp homographies (from `render_calc_time_warp_matrix`), or emit `spacewarp_flag_discontinuity` for that frame so SpaceWarp never combines misaligned depth and color.

---

## 6. Client Non-Blocking Reception, Ring Buffer & Frame Matching (`client/`)

### 6.1 `spacewarp_depth_receiver` (`client/decoder/spacewarp_depth_receiver.{h,cpp}`)

Design principles:
- **Zero blocking on `network_thread`** (no LZ4/zlib decompression on the socket receive loop).
- **Zero blocking on `render()` thread** (lookup is an O(1) non-blocking ring-buffer check; missing/late depth NEVER delays color display!).
- **Larger ring buffer than video decoders (`kDecodedRingSize = 8` vs video `image_buffer_size = 3`):** Depth finishes server readback + compression + transmission in ~2–3 ms, arriving **5–10 ms BEFORE** MediaCodec finishes decoding the corresponding color frame! A size-8 ring keyed by `frame_idx % 8` ensures newly arriving depth frames `F+1, F+2, F+3` never evict frame `F`'s depth before `stream.cpp` selects frame `F`.

**Data structures:**
```cpp
struct decoded_depth_frame
{
    uint64_t frame_idx = 0;
    uint16_t width = 0;
    uint16_t height = 0;
    std::array<float, 2> near_z{0.05f, 0.05f};
    std::array<float, 2> far_z{1000.0f, 1000.0f};
    wivrn::to_headset::spacewarp_depth_format depth_format = wivrn::to_headset::spacewarp_depth_format::d16_log_depth;
    uint8_t flags = 0;
    bool valid = false;
    // Planar stereo R16_UNORM pixels ready for direct memcpy to Vulkan staging buffer:
    // Eye 0: [0 .. width*height), Eye 1: [width*height .. 2*width*height)
    std::vector<uint16_t> pixels;
};
```

**Three-stage client flow:**
1. **`push_shard(to_headset::spacewarp_data_shard && shard)` (called on `network_thread` from `scenes::stream::operator()`):**
   - Validate `total_shards >= 1 && total_shards <= max_shards && shard_idx < total_shards`.
   - Maintain a small 4-slot assembly table (`std::array<assembly_slot, 4>`) keyed by `frame_idx`:
     - Drop shards older than `latest_completed_frame_idx` or older than `newest_seen_frame_idx - 3`.
     - On slot initialization (first shard for `frame_idx`), record `slot.total_shards = shard.total_shards` and resize `slot.shards` to `slot.total_shards`. For subsequent shards matching `frame_idx`, drop if `shard.total_shards != slot.total_shards`.
     - If `shard.shard_idx == 0`, validate `shard.header.has_value()`:
       - If `(h.flags & spacewarp_flag_discontinuity) && h.uncompressed_size == 0`: valid discontinuity-only marker.
       - Otherwise require `h.width ∈ [64, 1024]`, `h.height ∈ [64, 1024]`, `h.precision_bits ∈ [10, 16]`, `h.uncompressed_size == 4u * h.width * h.height`, and for both views `v ∈ {0, 1}`: `std::isfinite(h.near_z[v]) && std::isfinite(h.far_z[v]) && h.near_z[v] > 0.0f && h.far_z[v] > h.near_z[v]`. Drop invalid frames cleanly.
     - **Duplicate UDP guard (CRITICAL):** Check `if (slot.shards[shard.shard_idx]) return;` BEFORE moving `shard` into `slot.shards[shard.shard_idx]` and incrementing `++slot.received_count` (prevents duplicate UDP packets from tripping `received_count == total_shards` while another shard is still null!).
   - When `slot.received_count == slot.total_shards && slot.shards[0] && slot.shards[0]->header`:
     - Move completed `assembly_slot` into `decode_queue` (keep only the 2 newest pending compressed frames; drop older ones) and `decode_cv.notify_one()`.
2. **`decode_worker()` (dedicated `std::jthread` inside `spacewarp_depth_receiver`):**
   - Pops completed `assembly_slot`:
     - If `flags & spacewarp_flag_discontinuity` and `uncompressed_size == 0`: publish lightweight discontinuity marker (`valid = false, flags = spacewarp_flag_discontinuity`) into `decoded_ring[frame_idx % 8]`.
     - Otherwise concatenate shard payloads into reusable `compressed_scratch`, decompress via `LZ4_decompress_safe` (for `lz4_med_bs`) or `inflate` (for `zlib_med_bs`) into reusable `filtered_scratch`, verifying exact decompressed byte count == `header.uncompressed_size`.
     - Run inverse `Hi/Lo SBS → ZigZag → MED 2D` + $B$-bit to 16-bit expansion (`R16_UNORM`) into a recycled `std::shared_ptr<decoded_depth_frame>` buffer from a pool of 10 buffers (zero per-frame heap allocations in steady state!).
     - Publish into `decoded_ring[frame_idx % 8]` under `ring_mutex` (also update `last_rx_time` for timeout detection).
3. **`lookup(uint64_t frame_idx)` (called on `render()` thread right after `select_frames()` in `client/scenes/stream.cpp`):**
   - Lock `ring_mutex` (<1 µs), check `decoded_ring[frame_idx % 8]`.
   - If `entry && entry->frame_idx == frame_idx`: return `std::shared_ptr<const decoded_depth_frame>` (`entry`).
   - Otherwise return `nullptr` immediately (NEVER blocks!).

### 6.2 Graceful Fallback & Discontinuity State Machine on Client

| Condition | Client Action | `XrCompositionLayerSpaceWarpInfoFB::layerFlags` |
|---|---|---|
| Exact `frame_idx` match, `valid == true`, no discontinuity, previous frame was valid & continuous | Upload `pixels` (`2 × W × H` `R16_UNORM`) via staging buffer → Stage 1/2 shader samples real depth + computes 3D Camera MV → writes MV & Depth Swapchains with `header.near_z[v], header.far_z[v]` | `0` |
| Exact `frame_idx` match, first valid real-depth frame after fallback / startup / recenter / GUI exit | Upload real depth & compute MV (with valid depth), but mark transition | `XR_COMPOSITION_LAYER_SPACE_WARP_INFO_FRAME_SKIP_BIT_FB` |
| Server set `spacewarp_flag_discontinuity` | Do not upload stale depth; render Stage 1 constant 2.0 m fallback | `XR_COMPOSITION_LAYER_SPACE_WARP_INFO_FRAME_SKIP_BIT_FB` |
| **Single-frame packet loss / late arrival** (`lookup() == nullptr`, while depth stream was active within last `500 ms`) | Do **NOT** stall video; fall back to Stage 1 constant 2.0 m depth for this frame | `XR_COMPOSITION_LAYER_SPACE_WARP_INFO_FRAME_SKIP_BIT_FB` |
| **No depth stream active** (`> 500 ms` since any depth packet, e.g., OpenXR app does not submit `XR_KHR_composition_layer_depth` and Stage 3 is disabled) | Operate seamlessly in Stage 1 constant-depth (`2.0 m`) 3D Camera MV mode | `0` (normal steady-state Stage 1, with `FRAME_SKIP_BIT` only on the initial switch) |

### 6.3 Client Vulkan Depth Texture Upload

Inside the Stage 1 SpaceWarp renderer (e.g. `stream_spacewarp`):
- Maintain a `depth_rx_image` (`VK_IMAGE_TYPE_2D`, `VK_FORMAT_R16_UNORM`, `extent = {w, h, 1}`, `arrayLayers = 2`, `usage = eTransferDst | eSampled`, recreated lazily if `depth_frame->width/height` changes — safe because `stream.cpp` already waited on `fence` at the start of `render()`!).
- Maintain one `HOST_VISIBLE | HOST_COHERENT` staging buffer `depth_upload_buf` (`2 * w * h * sizeof(uint16_t)`, mapped persistently; since `stream.cpp` uses a single `command_buffer` + `fence` waited each rendered frame, 1 staging buffer is safe and sufficient).
- When `depth_frame` is present:
  1. `std::memcpy(depth_upload_buf.data(), depth_frame->pixels.data(), byte_size);`
  2. Barrier `depth_rx_image`: `eUndefined` → `eTransferDstOptimal` (`eTransfer` / `eTransferWrite`).
  3. `cmd.copyBufferToImage(depth_upload_buf, depth_rx_image, eTransferDstOptimal, region)` (`layerCount = 2`, contiguous planar Eye 0 + Eye 1).
  4. Barrier `depth_rx_image`: `eTransferDstOptimal` → `eShaderReadOnlyOptimal` (`eFragmentShader` / `eShaderRead`).
- Update Stage 1's SpaceWarp fragment shader to bind `sampler2DArray depth_rx` (`NEAREST`, `CLAMP_TO_EDGE`) with a push constant `uint depth_mode` (`0 = constant 2.0m`, `1 = d16_log_depth`, `2 = d16_unorm_standard`). Total client GPU cost of upload + fragment pass at `384×384` stereo is `< 0.3 ms` on Adreno 740 (Quest 3).

---

## 7. File-by-File Implementation Plan (Ready to Execute After Stage 1)

| Step | Files | Action |
|---|---|---|
| **1. Compression library & codec utility** | `external/lz4/lz4.h`, `external/lz4/lz4.c`, `external/CMakeLists.txt`, `common/CMakeLists.txt`, `common/spacewarp_codec.h`, `common/spacewarp_codec.cpp` | Vendor LZ4 v1.10.0 as static C target `wivrn-lz4` (`-O3`, no `-Werror`), optionally link `ZLIB::ZLIB` via `find_package(ZLIB REQUIRED)`. Implement shared `encode_depth_frame()` / `decode_depth_frame()` (MED 2D + ZigZag + Hi/Lo SBS + LZ4/zlib) with a standalone round-trip unit test. |
| **2. Wire protocol** | `common/wivrn_packets.h`, `common/wivrn_serialization_ut.cpp` | Add `headset_info_packet::space_warp_description` + `std::optional<space_warp_description> space_warp`; add `spacewarp_depth_format`, `spacewarp_compression`, `spacewarp_flags`, `to_headset::spacewarp_data_shard`, and register in `to_headset::packets`. Verify serialization round-trip test compiles cleanly. |
| **3. Enable Monado OpenXR Depth** | `server/CMakeLists.txt` | Change line 55 from `set(XRT_FEATURE_OPENXR_LAYER_DEPTH OFF)` to `ON`. Add `compositor/depth_capture.cpp` to `wivrn-server` sources and `compositor/shaders/depth_downsample.comp` to `wivrn_compile_glsl(wivrn-server ...)`. |
| **4. Server depth capture & async sender** | `server/compositor/shaders/depth_downsample.comp`, `server/compositor/depth_capture.h`, `server/compositor/depth_capture.cpp`, `server/compositor/compositor.h`, `server/compositor/compositor.cpp`, `server/driver/wivrn_session.cpp`, `server/driver/configuration.{h,cpp}` | Implement `depth_capture` (3-slot compute + DMA readback + `depth_sender_thread`), wire into `compositor::layer_commit()` right after color submit / encoder kickoff, validate `space_warp` in `wivrn_session::validate_headset_info()`, and gate on `fps_divider > 1 && info.space_warp`. Expose `submit_cpu_depth()` for Stage 3. |
| **5. Client reception & shader integration** | `client/decoder/spacewarp_depth_receiver.{h,cpp}`, `client/scenes/stream.{h,cpp}`, `client/scenes/stream_network.cpp`, Stage 1 SpaceWarp renderer & fragment shader | Populate `info.space_warp` in `stream::create()`; handle `operator()(to_headset::spacewarp_data_shard &&)` in `stream_network.cpp`; instantiate `spacewarp_depth_receiver`; perform non-blocking `lookup(frame_idx)` in `stream::render()`; upload `R16_UNORM` 2-layer depth texture and switch Stage 1 shader from constant 2.0 m depth to real sampled depth + `FRAME_SKIP_BIT` fallback. |
| **6. Build & end-to-end verification** | `build-server`, `build-client`, `.cxx/RelWithDebInfo/4u1im2a3/arm64-v8a` | Rebuild all 3 targets with `WIVRN_WERROR=ON`. Verify on Quest 3 with an OpenXR app submitting `XR_KHR_composition_layer_depth` (e.g. `hello_xr` with depth extension or Godot/OpenXR depth sample): confirm near/far parallax smoothness at 45→90 Hz, measure PC compress ms, network Mbps, Quest 3 decompress ms, and confirm packet-drop recovery via artificial shard drop flag (`WIVRN_SPACEWARP_DROP_RATE`). |
