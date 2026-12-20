# WiVRn Application SpaceWarp — Stage 3 Blueprint: DXVK Depth Extraction & Decoupled Server IPC Sidecar

> **Author:** `server-proto-arch`  
> **Status:** Design Blueprint (Implementation-Ready)  
> **Parent Plan:** [`docs/PLAN-spacewarp.md`](../PLAN-spacewarp.md) (Stage 3)  
> **Precedent Conventions:** [`docs/PLAN-external-gaze-foveation.md`](../PLAN-external-gaze-foveation.md), `server/driver/external_gaze.{h,cpp}`, `server/driver/configuration.{h,cpp}`, `docs/configuration.md`, commit `96e162f1` (`GAZ2` shared-memory design)  
> **Prerequisite:** Stage 2 (`depth_capture::submit_cpu_depth()`, `spacewarp_data_shard`, client real-depth shader)

---

## 1. Objective & Architectural Choice (Scheme A)

Most PCVR games running via Proton + OpenVR (`xrizer` / OpenComposite) — notably **VRChat (Unity DX11 Forward + MSAA)** — do **not** submit OpenXR `XR_KHR_composition_layer_depth` layers. Stage 3 feeds stereo depth from such games into Stage 2's WiVRn server pipeline using **Scheme A (Decoupled IPC Sidecar)**.

### Why Scheme A over Scheme B (xrizer OpenXR Depth Injection)
1. **Strict upstream-friendly decoupling (aligned with `PLAN-external-gaze-foveation.md`):** WiVRn server remains 100% free of game-, Unity-, VRChat-, or DXVK-specific heuristics. It implements only a small, source-agnostic external-depth receiver (mirroring `server/driver/external_gaze.{h,cpp}`).
2. **Zero OpenVR/xrizer plumbing overhead:** Unity/VRChat submits color via OpenVR `IVRCompositor::Submit` without `Submit_TextureWithDepth`; injecting a depth swapchain through `xrizer` (Rust) would require cross-process Vulkan handle plumbing between DXVK, Wine, xrizer, and Monado.
3. **Producer-agnostic:** Any producer — patched DXVK (`d3d11.dll`), a native Vulkan layer, or our standalone mock test script — uses the exact same binary IPC contract.

---

## 2. Critical Platform Boundary: Wine/Proton PE (`d3d11.dll`) vs Native Linux (`wivrn-server`)

A crucial real-world constraint determines the primary IPC transport:

- Under **Proton / Wine**, DXVK's `d3d11.dll` is compiled as a **Windows PE binary (MinGW-w64)**, NOT a native Linux ELF `.so`.
  - A Windows PE DLL **cannot** directly issue Linux `AF_UNIX`, `memfd_create()`, `SCM_RIGHTS`, or `clock_gettime()` syscalls without patching Wine's Unix-side `winevulkan.so` / `ntdll.so`.
  - A Windows PE DLL **CAN** natively open `/dev/shm/...` via Win32 `CreateFileW(L"Z:\\dev\\shm\\...", ...)` + `CreateFileMappingW` + `MapViewOfFile` (the exact proven mechanism used by `dxvk-steam-frame-dfr` and WiVRn's historical `GAZ2` commit `96e162f1`!), AND can send loopback UDP datagrams to `127.0.0.1:<port>` via Winsock2 (`sendto`).
- **PCIe Bandwidth Reality Check:** Because Stage 2 compresses depth on the host CPU (MED + ZigZag + LZ4) before UDP sharding:
  - *DMA-BUF path:* DXVK GPU downsample → export DMA-BUF → WiVRn GPU imports DMA-BUF → **1 PCIe readback** to CPU staging buffer → LZ4 compress.
  - *Shared-Memory Ring path:* DXVK GPU downsample → **1 PCIe readback** to host-cached staging buffer → 576 KB RAM `memcpy` (~0.05 ms) into `/dev/shm` ring slot → WiVRn CPU reads directly into LZ4 compressor.
  - Both paths incur **exactly one PCIe transfer**! The SHM ring avoids all Wine PE-to-Unix `SCM_RIGHTS` thunks and cross-process Vulkan sync hazards while delivering identical PCIe cost.

### Hybrid Two-Mode Transport Design
1. **Mode 1 (Primary — Stage 3 MVP, works out-of-the-box with Proton DXVK PE `d3d11.dll`):**
   - **4-Slot Lock-Free Shared Memory Ring** backed by `/dev/shm/wivrn_ext_depth` (Wine path `Z:\dev\shm\wivrn_ext_depth`, configurable via `config.json` and `WIVRN_DEPTH_SHM_PATH`) with seqlock protection.
   - **Optional Loopback UDP Notification (`127.0.0.1:9022`, right next to `external-gaze`'s `127.0.0.1:9021`)**: tiny 24-byte ping sent on each published frame so WiVRn records arrival time directly in Linux `CLOCK_MONOTONIC` (eliminating any Wine `QueryPerformanceCounter` epoch offset ambiguity!) and logs producer rate/latency stats.
2. **Mode 2 (Optional Extension — Native Linux Vulkan Layers / Future Stage 4 GPU Optical Flow):**
   - **Unix Domain Socket (`$XDG_RUNTIME_DIR/wivrn/external_depth.sock`, `AF_UNIX`, `SOCK_SEQPACKET`)** with `SO_PEERCRED` UID validation and `SCM_RIGHTS` fd passing for zero-copy `VK_EXT_external_memory_dma_buf` + `VK_KHR_external_semaphore_fd` GPU import (all three extensions are already enabled in `server/utils/wivrn_vk_bundle.cpp:234-251`!).

---

## 3. Configuration & Lifecycle Conventions (Aligned with `external_gaze`)

### 3.1 `config.json` Schema (`server/driver/configuration.{h,cpp}`, `docs/configuration.md`)

Mirrors `external-gaze` (`configuration.h:69-74`, `configuration.cpp:228-233`, `docs/configuration.md:148-177`):

```json
{
	"external-depth": {
		"enabled": false,
		"shm-path": "/dev/shm/wivrn_ext_depth",
		"udp-port": 9022,
		"unix-socket": "",
		"max-frame-age-ms": 35,
		"timeout-ms": 200
	}
}
```

C++ struct inside `wivrn::configuration`:
```cpp
struct
{
	bool enabled = false;
	std::string shm_path = "/dev/shm/wivrn_ext_depth"; // overrideable by WIVRN_DEPTH_SHM_PATH
	int udp_port = 9022;                               // loopback 127.0.0.1 only; 0 = SHM-poll only
	std::string unix_socket;                           // optional Mode 2 SOCK_SEQPACKET path (empty = disabled)
	std::chrono::milliseconds max_frame_age{35};       // per-frame freshness gate for compositor matching
	std::chrono::milliseconds timeout{200};            // producer-lost timeout (emits discontinuity)
} external_depth;
```

### 3.2 Ownership & Lifecycle (`server/driver/wivrn_session.{h,cpp}`)
- Owned as `std::optional<external_depth_receiver> external_depth;` inside `wivrn::wivrn_session` (right beside `std::optional<external_gaze_receiver> external_gaze;` at `wivrn_session.h:108`).
- Constructed in `wivrn_session::create_session()` (right after `external_gaze.emplace(...)` at `wivrn_session.cpp:368-382`) only when `conf.external_depth.enabled && self->get_info().space_warp.has_value()`.
- When `wivrn_session` starts/updates `fps_divider` (on `settings_changed`), it updates the SHM header's `active_fps_divider` atomic field so DXVK immediately stops wasting GPU time on depth readback whenever `fps_divider == 1`!
- On destruction, clears `server_active = 0`, `munmap`s the SHM region (keeping or unlinking file cleanly), stops `std::jthread`, and closes sockets.

---

## 4. Exact Binary IPC Protocol & Shared Memory Layout

All multi-byte integers and IEEE-754 floats are **little-endian** (`static_assert(std::endian::native == std::endian::little)`).

### 4.1 Mode 1: File-Backed Shared Memory Ring (`WVD1`)

**File security & setup (matching `96e162f1` `gaze_shm_writer`):**
- Opened by WiVRn server with `open(path, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600)`.
- Verified with `fstat(fd, &st)`: MUST satisfy `S_ISREG(st.st_mode) && st.st_uid == getuid()`.
- Protected against two WiVRn server instances fighting over the same file via `flock(fd, LOCK_EX | LOCK_NB)`.
- Sized to `sizeof(external_depth_shm)` via `ftruncate` and mapped `PROT_READ | PROT_WRITE, MAP_SHARED`.
- **Flatpak note:** For Flatpak WiVRn where `/dev/shm` may not be shared with host Steam/Proton, set `"shm-path"` (and `DXVK_WIVRN_DEPTH_SHM`) inside `$XDG_RUNTIME_DIR/wivrn/external_depth.shm` (tmpfs, user-owned `0700`, already shared with Pressure Vessel).

**Memory Layout (`kNumSlots = 4`, `kMaxSlotPixels = 512 * 512 * 2`, Total Size ≈ `4.00 MB`):**

```cpp
namespace wivrn::ext_depth_ipc
{

inline constexpr uint32_t kShmMagic   = 0x31445657u; // "WVD1"
inline constexpr uint32_t kShmVersion = 1u;
inline constexpr uint32_t kNumSlots   = 4u;
inline constexpr uint32_t kMaxDim     = 512u;        // max per-eye width/height in SHM slot
inline constexpr uint32_t kMaxPixels  = kMaxDim * kMaxDim * 2u; // 524,288 uint16_t = 1,048,576 B

enum slot_flags : uint32_t
{
	slot_flag_valid         = 1u << 0, // Depth payload is valid
	slot_flag_reversed_z    = 1u << 1, // Only meaningful when depth_format == raw_perspective; d16_log_depth is always normalized
	slot_flag_infinite_far  = 1u << 2, // Source projection had infinite farZ (clamped to far_z)
	slot_flag_discontinuity = 1u << 3, // Scene/camera cut detected by producer (e.g., world load / teleport)
	slot_flag_stereo_spi    = 1u << 4, // Informational: captured from Single-Pass Instanced Texture2DArray
};

// Server -> Producer control block (64-byte cacheline, written ONLY by WiVRn server)
struct alignas(64) server_control_t
{
	uint32_t magic;                // Offset  0: kShmMagic ("WVD1")
	uint32_t version;              // Offset  4: kShmVersion (1)
	uint32_t total_size;           // Offset  8: sizeof(external_depth_shm)
	uint32_t server_active;        // Offset 12: 1 while session active & accepting depth, 0 on shutdown
	uint16_t requested_width;      // Offset 16: Target per-eye width (e.g. 384)
	uint16_t requested_height;     // Offset 18: Target per-eye height (e.g. 384)
	uint8_t  requested_format;     // Offset 20: spacewarp_depth_format (1 = d16_log_depth)
	uint8_t  requested_precision;  // Offset 21: quantization bits (default 12)
	uint8_t  active_fps_divider;   // Offset 22: current fps_divider (>1 means producer SHOULD export)
	uint8_t  reserved0;            // Offset 23: 0
	uint64_t server_frame_id;      // Offset 24: latest compositor frame.rendering.id (atomic release)
	int64_t  server_monotonic_ns;  // Offset 32: WiVRn CLOCK_MONOTONIC at latest layer_commit (atomic release)
	uint32_t server_pid;           // Offset 40: WiVRn server PID (diagnostic)
	uint32_t reserved1[5];         // Offset 44..63: zero-padded to 64 bytes
};
static_assert(sizeof(server_control_t) == 64);

// Producer -> Server directory block (64-byte cacheline, written ONLY by producer)
struct alignas(64) producer_header_t
{
	uint32_t producer_magic;       // Offset  0: kShmMagic ("WVD1") once producer attached
	uint32_t producer_version;     // Offset  4: kShmVersion (1)
	uint32_t latest_slot;          // Offset  8: diagnostic mirror of latest_frame_seq % kNumSlots (authoritative index is latest_frame_seq % kNumSlots)
	uint32_t reserved0;            // Offset 12: 0
	uint64_t latest_frame_seq;     // Offset 16: monotonically increasing producer frame counter (atomic release)
	uint64_t producer_pid;         // Offset 24: producer PID / Wine PID (diagnostic)
	uint32_t reserved1[8];         // Offset 32..63: zero-padded to 64 bytes
};
static_assert(sizeof(producer_header_t) == 64);

// Per-slot metadata header (64 bytes, immediately followed by planar stereo uint16_t payload)
struct alignas(64) depth_slot_header_t
{
	uint32_t state_seq;            // Offset  0: Seqlock counter: ODD = writer busy, EVEN = stable readable snapshot
	uint32_t flags;                // Offset  4: bitmask of slot_flags
	uint64_t frame_seq;            // Offset  8: producer monotonic frame sequence number
	int64_t  producer_timestamp_ns;// Offset 16: producer CLOCK_MONOTONIC (or QPC converted to ns)
	uint64_t echoed_server_frame;  // Offset 24: server_control.server_frame_id observed when frame was rendered
	uint16_t width;                // Offset 32: actual per-eye width written (<= kMaxDim)
	uint16_t height;               // Offset 34: actual per-eye height written (<= kMaxDim)
	uint8_t  depth_format;         // Offset 36: spacewarp_depth_format (1 = d16_log_depth, 0 = d16_unorm_standard)
	uint8_t  precision_bits;       // Offset 37: quantization bits (10..16, matches requested_precision)
	uint16_t reserved0;            // Offset 38: 0
	float    near_z[2];            // Offset 40: per-eye positive near clip (meters, > 0)
	float    far_z[2];             // Offset 48: per-eye positive finite far clip (meters, > near_z)
	uint32_t payload_bytes;        // Offset 56: 2 * width * height * sizeof(uint16_t)
	uint32_t reserved1;            // Offset 60: 0
};
static_assert(sizeof(depth_slot_header_t) == 64);

struct alignas(64) depth_slot_t
{
	depth_slot_header_t hdr;
	// Planar stereo depth samples:
	//   Eye 0 (left):  [0 .. width*height)
	//   Eye 1 (right): [width*height .. 2*width*height)
	// Values are quantized to [0 .. (1 << precision_bits) - 1] in host little-endian uint16_t.
	uint16_t pixels[kMaxPixels];
};

struct external_depth_shm
{
	server_control_t  server;            // Offset   0..63
	producer_header_t producer;          // Offset  64..127
	depth_slot_t      slots[kNumSlots];  // Offset 128.. (4 * (64 + 1,048,576) = 4,194,560 bytes)
};

} // namespace wivrn::ext_depth_ipc
```

**Lock-Free Seqlock Read/Write Protocol (Zero Mutexes, Crash-Safe):**
- **Producer write (always deterministic slot `s = frame_seq % kNumSlots` with monotonic `frame_seq >= 1`):**
  1. Load `old = __atomic_load_n(&slot.hdr.state_seq, __ATOMIC_RELAXED)`.
  2. Store odd `seq_odd = (old + 1u) | 1u` into `slot.hdr.state_seq` with `__ATOMIC_RELAXED`, followed by `std::atomic_thread_fence(std::memory_order_acq_rel)` (orders the odd-seq store strictly before all subsequent header/pixel writes).
  3. Fill `slot.hdr` fields (`flags`, `frame_seq`, `width`, `height`, `near_z`, `far_z`, `payload_bytes`, ...) and copy `payload_bytes` into `slot.pixels`.
  4. Store even `seq_even = seq_odd + 1u` into `slot.hdr.state_seq` with `__ATOMIC_RELEASE` (orders all header + pixel writes before making the slot readable).
  5. Store `producer.latest_slot = s` (`__ATOMIC_RELAXED`, diagnostic) and `producer.latest_frame_seq = frame_seq` with `__ATOMIC_RELEASE` (single authoritative commit word).
  6. *(Optional)* Send 24-byte UDP notification packet to `127.0.0.1:9022`.
- **WiVRn Server read (non-blocking inside `external_depth_receiver::try_acquire_frame()`):**
  1. Check `producer.producer_magic == kShmMagic && producer.producer_version == kShmVersion`.
  2. Load `latest_seq = __atomic_load_n(&producer.latest_frame_seq, __ATOMIC_ACQUIRE)`. If `latest_seq == 0 || latest_seq <= last_consumed_seq`, no new frame arrived → return `std::nullopt`.
  3. Derive slot deterministically from `latest_seq`: `uint32_t s = uint32_t(latest_seq % kNumSlots);` (eliminates any `latest_slot`/`latest_frame_seq` skew between two separate atomics!).
  4. Load `s1 = __atomic_load_n(&slots[s].hdr.state_seq, __ATOMIC_ACQUIRE)`. If `(s1 & 1u) || s1 == 0` (writer currently overwriting slot `s` or slot uninitialized), fall back once to previous slot `s = (s + kNumSlots - 1u) % kNumSlots`, re-load `s1 = __atomic_load_n(&slots[s].hdr.state_seq, __ATOMIC_ACQUIRE)`, and if still `(s1 & 1u) || s1 == 0` return `std::nullopt`.
  5. Copy `depth_slot_header_t hdr = slots[s].hdr;` to a local struct and validate: `hdr.frame_seq > last_consumed_seq`, `hdr.frame_seq <= latest_seq`, `(hdr.flags & slot_flag_valid) != 0` (or handle `slot_flag_discontinuity`), `hdr.width/height ∈ [64, kMaxDim]`, `hdr.payload_bytes == 4u * hdr.width * hdr.height`, `hdr.precision_bits ∈ [10, 16]`, and for both views `std::isfinite(hdr.near_z[v]) && std::isfinite(hdr.far_z[v]) && hdr.near_z[v] > 0.0f && hdr.far_z[v] > hdr.near_z[v]`.
  6. Copy `hdr.payload_bytes` (~576 KB, ~50 µs) from `slots[s].pixels` into Stage 2's `depth_capture` CPU slot buffer.
  7. Execute `std::atomic_thread_fence(std::memory_order_acquire);` (prevents header/pixel reads in Steps 5–6 from sinking past the closing seqlock check!), then load `s2 = __atomic_load_n(&slots[s].hdr.state_seq, __ATOMIC_RELAXED)`. If `s1 != s2` (torn read), discard and return `std::nullopt` (triggers single-frame `FRAME_SKIP_BIT`, never uses corrupted depth!).
  8. Record `last_consumed_seq = hdr.frame_seq` and return valid depth frame!

### 4.2 Optional Loopback UDP Notification Packet (`127.0.0.1:9022`, 24 bytes)

Matches `external_gaze_receiver::packet` (`server/driver/external_gaze.h:43-55`):

| Offset | Type | Field | Description |
|---|---|---|---|
| 0 | `uint32_t` | `magic` | `0x50445657` (`"WVDP"`) |
| 4 | `uint16_t` | `version` | `1` |
| 6 | `uint16_t` | `slot_idx` | Ring slot index `[0..3]` just finalized |
| 8 | `uint64_t` | `frame_seq` | Matches `slots[slot_idx].hdr.frame_seq` |
| 16 | `int64_t` | `producer_timestamp_ns` | Producer timestamp (for delta/jitter logging) |

When `external_depth_receiver`'s background `std::jthread` receives a valid `"WVDP"` packet via `poll()` + `recv()`, it records `slot_rx_monotonic_ns[slot_idx] = os_monotonic_get_ns()`. This gives WiVRn an exact Linux `CLOCK_MONOTONIC` arrival timestamp immune to any Wine `QPC` clock epoch discrepancy!

### 4.3 Mode 2 Extension: Native Linux Unix Domain Socket (`SOCK_SEQPACKET` + `SCM_RIGHTS` DMA-BUF)

For native Linux producers (or future Stage 4 server-side GPU optical flow where keeping depth in VRAM avoids a CPU roundtrip):
- Socket path: `$XDG_RUNTIME_DIR/wivrn/external_depth.sock` (`AF_UNIX`, `SOCK_SEQPACKET`, `SOCK_CLOEXEC`), validated via `getsockopt(fd, SOL_SOCKET, SO_PEERCRED, ...)`: reject if `cred.uid != getuid()`.
- Messages (fixed 64-byte little-endian frames, `magic = "WVD2"`):
  1. **Server → Producer (`MSG_HELLO`):** `requested_width`, `requested_height`, `active_fps_divider`, `vk_device_uuid[16]` (from `compositor::sys_info()` so producer verifies same GPU!).
  2. **Producer → Server (`MSG_REGISTER_DMABUF` + `SCM_RIGHTS` `[dma_buf_fd, optional_sync_sem_fd]`):** `slot_idx`, `width`, `height`, `vk_format` (e.g. `VK_FORMAT_R16_UNORM` or `D32_SFLOAT`), `drm_format_modifier`, `stride_bytes`, `alloc_size`, `mem_type_bits`. WiVRn imports via `VK_EXT_external_memory_dma_buf` (`vkImportMemoryFdKHR`).
  3. **Producer → Server (`MSG_FRAME`):** Same fields as `depth_slot_header_t` + `timeline_wait_value` (if using external timeline semaphore) or implicit sync.
  4. **Disconnect (`POLLHUP` / `recv == 0`):** WiVRn immediately destroys imported VkImage/VkDeviceMemory and falls back cleanly.

*Stage 3 implementation starts with Mode 1 (SHM Ring + optional UDP ping), which requires ~250 LOC in WiVRn server and works immediately with Proton DXVK.*

---

## 5. Frame Alignment, Staleness & Priority Policy

### 5.1 Frame Timeline (VRChat DX11 → DXVK → xrizer → Monado → WiVRn)

```
t = 0.0 ms   VRChat DX11 opaque/3D scene pass finishes (Color + MSAA Depth-Stencil complete)
t = 0.05 ms  DXVK hooks end-of-depth-pass -> dispatches 384x384 compute downsample +
             vkCmdCopyBuffer to host-cached staging buffer + signals depth_fence[k]
t = 0.2 ms   depth_fence[k] signals on GPU (in parallel while VRChat runs Bloom/Tonemap/UI!)
t = 2.5 ms   VRChat finishes post-processing & calls IVRCompositor::Submit() / Flush()
t = 2.6 ms   DXVK checks vkGetFenceStatus(depth_fence[k]) == VK_SUCCESS (0 ms stall!)
             -> copies 576 KB into SHM ring slot[k % 4], bumps state_seq + latest_frame_seq
             -> sends 24B UDP ping to 127.0.0.1:9022
t = 2.7 ms   WiVRn external_depth_receiver stamps rx_monotonic_ns = os_monotonic_get_ns()
t = 3.0 ms   xrizer calls xrEndFrame() -> Monado -> WiVRn compositor::layer_commit(frame_id)
t = 3.05 ms  compositor::layer_commit() checks depth source priority:
             - No native XRT_LAYER_PROJECTION_DEPTH
             - external_depth_receiver has fresh unconsumed slot (age = 0.35 ms < 35 ms)
             -> calls depth_capture::submit_cpu_depth(frame.rendering.id, ext_frame)
t = 3.7 ms   depth_sender_thread finishes MED+ZigZag+LZ4 and sends UDP spacewarp_data_shard
             tagged with frame_idx = frame.rendering.id (exact 0-frame lag match!)
```

### 5.2 Matching, Timeout & Discontinuity Rules

Inside `compositor::layer_commit()`:
1. **Update server control block:** Write `server.server_frame_id = frame.rendering.id`, `server.server_monotonic_ns = now_ns`, and `server.active_fps_divider = settings->fps_divider` (atomic release).
2. **Depth Source Priority Order:**
   - **Priority 1 — Native OpenXR (`XRT_LAYER_PROJECTION_DEPTH`):** Always preferred if present in `layer_accum` (exact per-view swapchain, `nearZ`/`farZ`, `pose`/`fov`, 0 risk of frame drift).
   - **Priority 2 — External IPC Sidecar (`external_depth_receiver`):** Used when no native depth layer is present, `fps_divider > 1`, `session.get_info().space_warp` is set, and `external_depth_receiver::try_acquire_frame(now_ns, max_frame_age)` succeeds.
   - **Priority 3 — None (Stage 1 Constant-Depth Fallback):** If neither source has a valid frame.
3. **Staleness & Duplicate Frame Rejection (CRITICAL):**
   - **Never reuse an already-consumed `frame_seq` for a newer compositor frame** (`hdr.frame_seq <= last_consumed_seq` → miss!). Pairing frame $k-1$'s depth with frame $k$'s color & pose causes severe edge tearing.
   - **Age gate:**
     - If UDP ping is enabled: `age = now_ns - rx_monotonic_ns`.
     - If SHM-only (UDP disabled): accept only if `hdr.frame_seq > last_consumed_seq` AND `hdr.echoed_server_frame >= prev_server_frame_id - 1` (proves the depth was generated within the last ~1 compositor frame!).
     - If `age > max_frame_age` (default `35 ms`, ~`1.5 ×` frame period at 45 fps): reject as stale.
   - **Fallback action on single missed/stale frame while producer is still alive (`time_since_last_valid < timeout_ms`):**
     - Send a 1-shard discontinuity packet (`spacewarp_flag_discontinuity`, `uncompressed_size = 0`) for `frame.rendering.id` so the Quest 3 client asserts `XR_COMPOSITION_LAYER_SPACE_WARP_INFO_FRAME_SKIP_BIT_FB` on that frame instead of tearing.
   - **Producer disconnect / timeout (`time_since_last_valid >= timeout_ms`, default `200 ms`):**
     - Log once (`U_LOG_I("External depth: timed out, disabling external depth until producer resumes")` — matching `external_gaze.cpp:140`), send one final `spacewarp_flag_discontinuity` packet, and stop sending depth packets so the client cleanly drops back into steady-state Stage 1 constant-depth mode.
   - **Source switch (`Native ↔ External`):** Always set `spacewarp_flag_discontinuity` on the first frame after switching sources.

### 5.3 Pairing by application frame (2026-12-20)

The rules of §5.2 pair the newest unconsumed depth with the compositor frame. Measured on Quest 3 at 120 Hz (VRChat at 60 fps): the echo lag was mostly 1–2 and 15–20 commits per second found no new depth within the 2.5 ms wait. Monado's multi compositor waits for the application's GPU fence and hands the frame over at the next compositor frame, so `server_frame_id` and the application frame drift apart by up to a frame. Every miss sent a discontinuity marker and the headset skipped synthesis on 2–3 frames (ASW 115 → 40–60 per second), and the matched depth could belong to the previous frame.

The fix tags each depth with the application frame it was captured for:

- Monado patch `patches/monado/0014-c-multi-add-frame-predicted-hook.patch`: `comp_multi_set_frame_predicted_hook()` reports the predicted display time each non overlay client gets from xrWaitFrame (`multi_compositor_predict_frame`).
- The server writes it to `server_control_t::app_display_time_ns` (offset 48, former `reserved1[1..2]`).
- DXVK (vrchat-dfr-linux patch 0003) reads it at Submit, next to `server_frame_id`, and echoes it in `producer_timestamp_ns` with `slot_flag_app_display_time` (bit 5). Wine's clock was never usable there.
- `layer_commit` reads the application's display time from the projection layer (`xrt_layer_data::timestamp`, the time the application passed back to xrEndFrame) and queues `{display time, frame index}` to `ext_depth_thread`, without waiting. The thread polls the 4 slots (`match_app_frame`, ±0.5 ms) every 250 µs until the depth of that frame lands (up to `WIVRN_EXT_DEPTH_LATE_MS`, default 12 ms after the commit; the headset needs it only when the video frame is displayed), then submits it for that frame index. Newer frames without this one: the producer skipped it, a discontinuity marker is sent at once. A repeated application frame gets the same depth again.
- Producers that do not tag (old DXVK, the mock) use §5.2 unchanged; old servers leave the field at 0 and new DXVK then does not tag.
- Diagnostics every 5 s: `External depth app frame pairing: matched after commit <1ms … | late= overwritten= other= | app frames=`.

---

## 6. DXVK Side Design & Patch Outline (VRChat / DX11 VR)

This work lives outside the WiVRn repository. **Decision (2026-12-19):** the producer patch goes into the user's existing **`vrchat-dfr-linux`** project (`/home/yuzu/项目/vrchat-dfr-linux`, branch `main`), next to its gaze-driven VRS patches, because VRChat is the main target. It is not a separate DXVK fork.

How that project is laid out (checked 2026-12-19):
- `dxvk/` is the upstream DXVK submodule. Changes are kept as a patch series in `patches/dxvk/` (`0001-dxvk-Add-gaze-driven-VRS-sources.patch`, `0002-dxvk-Hook-gaze-driven-VRS-into-rendering.patch`), managed by `scripts/dxvk-patches.sh`. The depth producer should be added as new patches in that series (e.g. `0003-…` for new sources, `0004-…` for the hooks), not as edits to the submodule.
- Build with `scripts/dev-container.sh build --proton <Proton>`, install with `scripts/proton.py install <Proton>`. The installer makes a `<Proton>-dfr` copy with the patched `d3d11.dll` / `dxgi.dll` and leaves the original Proton build untouched, which is also the rollback path.
- Code to reuse: `src/dxvk/dxvk_gaze_shm.h` / `dxvk_gaze_source.cpp` already open `Z:\dev\shm\vrchat_dfr_gaze` with `CreateFileMappingA` (same mechanism as the `WVD1` SHM in §4). The VRS hook in `dxvk_context.cpp` already identifies VRChat's scene pass (the RGBA16F pass, `fmt=97`, with a Y flip), so the stereo DSV search in §6.1 can start from that pass.
- Tests: `scripts/test-dxvk-e2e.sh` runs the built DLLs under Wine on a real Vulkan driver. A depth check (publish to SHM, compare with the rendered scene) can be added there, with the WiVRn side checked by `tests/test_external_depth.cpp`.

### 6.1 Locating VRChat's Main Stereo Depth-Stencil Texture (Before Post-Processing / UI)

Inspired by community DXVK VRChat foveated rendering patches (`dxvk-steam-frame-dfr`):
1. **Candidate Depth-Stencil Heuristic (`D3D11DeviceContext::OMSetRenderTargets` / `DrawIndexed*`):**
   - Track the currently bound `D3D11DepthStencilView` (`DSV`) during opaque 3D rendering:
     - Format is depth or depth-stencil (`DXGI_FORMAT_D32_FLOAT`, `D24_UNORM_S8_UINT`, `D32_FLOAT_S8X24_UINT`, or typeless equivalents `R32_TYPELESS` / `R24G8_TYPELESS` / `R32G8X24_TYPELESS`).
     - Resolution matches the stereo eye render target (`width >= 1024 && height >= 1024`, aspect ratio near eye RT; excludes shadow maps which are typically square power-of-two like `2048×2048` bound WITHOUT a color render target or with `Viewport` matching shadow cascades, AND excludes mirrors/cameras which render to smaller RTs or different array sizes!).
     - **Single-Pass Instanced (SPI) Stereo (VRChat default in Unity 2022+):** `arraySize == 2` (`D3D11_DSV_DIMENSION_TEXTURE2DARRAY` or `TEXTURE2DMSARRAY`) bound alongside a matching `arraySize == 2` color RTV with significant 3D draw call count (`>= N` indexed draws, e.g., `>= 10`, filtering out 1-draw fullscreen blits/UI clears).
     - **Multi-Pass Stereo fallback:** Two sequential full-eye `arraySize == 1` DSVs (`eye 0` then `eye 1`) with matching eye dimensions and color RTVs before `Submit`.
2. **Capture Trigger Point (Before Post-Processing / UI Overwrites Depth):**
   - Hook when the application **unbinds** the qualifying main stereo DSV (via `OMSetRenderTargets` switching to a post-processing RT with `pDepthStencilView == nullptr` or to a different RT/UI depth buffer, OR right before `ClearDepthStencilView` on that DSV, OR right before `ResolveSubresource` / `Flush` if still bound).
   - At that exact point in the DXVK Vulkan command stream (`DxvkContext`), the main 3D scene depth is **100% complete** and **unpolluted by 2D UI / Bloom / Tonemapping**!
   - **Important Unity VRChat detail — MSAA Depth (`2x / 4x / 8x`):**
     - VRChat uses Unity Forward Rendering with **MSAA enabled by default** (`VK_SAMPLE_COUNT_4_BIT` is common).
     - Therefore the DXVK capture compute shader MUST have two pipeline variants:
       - `sampleCount == 1`: `sampler2DArray` / `sampler2D` via `texelFetch(src, ivec3(x, y, eye), 0).r`
       - `sampleCount > 1`: `sampler2DMSArray` / `sampler2DMS` via `texelFetch(src, ivec3(x, y, eye), sampleIdx).r`, reducing across `sampleIdx ∈ [0, sampleCount)` using closest-depth (`reversed_z ? max : min`)!
     - Ensure DXVK creates the underlying Vulkan depth image with `VK_IMAGE_USAGE_SAMPLED_BIT` enabled when it matches the candidate DSV heuristic (DXVK already sets `VK_IMAGE_USAGE_SAMPLED_BIT` for `D3D11_BIND_SHADER_RESOURCE` textures; for pure `D3D11_BIND_DEPTH_STENCIL` textures, add `VK_IMAGE_USAGE_SAMPLED_BIT` if format properties support `VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT` — true on all desktop NVIDIA/AMD/Intel GPUs).

### 6.2 Determining `(nearZ, farZ, reversed_z)` in DXVK (3-Tier Strategy)

DX11 does not pass OpenXR clip planes to DXVK, and VRChat worlds can customize camera `nearClip` (`0.01 m .. 0.05 m`) and `farClip` (`500 m .. 5000 m`).

1. **Tier 1 — Auto-detect Reversed-Z (100% deterministic):**
   - Observe `ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH, depth_clear, ...)` and bound `D3D11_DEPTH_STENCIL_DESC::DepthFunc`:
     - `depth_clear <= 0.01f` and `DepthFunc ∈ {GREATER, GREATER_EQUAL}` ⇒ **`reversed_z = true`** (Unity DX11 standard!).
     - `depth_clear >= 0.99f` and `DepthFunc ∈ {LESS, LESS_EQUAL}` ⇒ **`reversed_z = false`**.
2. **Tier 2 — Projection Matrix / `UnityPerCamera` Constant Buffer Sniffing (Automatic per-world `nearZ`/`farZ`):**
   - On the first qualifying 3D opaque draw call of the frame (once per frame, negligible cost on CPU shadow copy of VS constant buffers `b0..b3`):
   - Scan 16-byte-aligned 4×4 matrices `M` matching a VR perspective projection fingerprint:
     - Zero off-diagonal structure (`|M[0][1]|, |M[0][3]|, |M[1][0]|, |M[1][3]|, |M[3][0]|, |M[3][1]|, |M[3][3]| < 1e-5`),
     - `|M[3][2]| ∈ [0.999, 1.001]` (typically `-1.0` for right-handed Unity/DX camera),
     - `M[0][0] ∈ [0.3, 2.5]` and `M[1][1] ∈ [0.3, 2.5]` (matching VR FOV ~45°–145°),
     - Asymmetric VR frustum `|M[0][2]| < 0.4, |M[1][2]| < 0.4`.
   - Extract `(nearZ, farZ)` from `(P22, P23)` (accounting for column-major vs row-major layout and sign of `P32`):
     - **Unity DX11 Reversed-Z (`d(near)=1, d(far)=0`, `P32 = -1`):**
       - If `|P22| < 1e-7` (infinite far): `nearZ = abs(P23)`, `farZ = +INFINITY` (clamped to `1000.0f` with `slot_flag_infinite_far`).
       - Else (finite far): `nearZ = abs(P23) / (1.0f + abs(P22))`, `farZ = abs(P23) / abs(P22)`.
     - **Standard-Z (`d(near)=0, d(far)=1`, `P32 = -1`):**
       - If `abs(abs(P22) - 1.0f) < 1e-5f` (infinite far): `nearZ = abs(P23)`, `farZ = +INFINITY` (clamped to `1000.0f` with `slot_flag_infinite_far`).
       - Else (finite far): `nearZ = abs(P23) / abs(P22)`, `farZ = abs(P23) / max(abs(P22) - 1.0f, 1e-6f)`.
   - Sanity-clamp (`nearZ ∈ [0.005, 2.0]`, `farZ > nearZ * 10.0`); smooth/lock only when consistent across 2+ draw calls to reject UI/skybox matrices.
3. **Tier 3 — Explicit Override (`dxvk.conf` / Environment Variables):**
   - `DXVK_WIVRN_DEPTH_SHM` (default `Z:\dev\shm\wivrn_ext_depth`)
   - `DXVK_WIVRN_DEPTH_UDP_PORT` (default `9022`, `0` to disable UDP ping)
   - `DXVK_WIVRN_DEPTH_NEAR` / `DXVK_WIVRN_DEPTH_FAR` / `DXVK_WIVRN_DEPTH_REVERSED` (optional manual overrides for debugging or games with obfuscated cbuffers)
   - `DXVK_WIVRN_DEPTH_FILTER` (`min` default, or `nearest`)

### 6.3 DXVK GPU Downsample & Zero-Stall Readback Flow

- Check `shm->server.server_active == 1 && shm->server.active_fps_divider > 1` once per frame (single atomic load — **zero overhead when AppSW is off or WiVRn isn't active!**).
- Read `(dst_w, dst_h) = (shm->server.requested_width, shm->server.requested_height)` and `precision_bits = shm->server.requested_precision`.
- Dispatch DXVK's internal Compute Shader (`dxvk_wivrn_depth_downsample.comp`) using the **exact same `d16_log_depth` formula and foreground-min filter** as Stage 2's `depth_downsample.comp` (§4.1–4.3 of `02-stage2-server-protocol-design.md`) → writes `2 * dst_w * dst_h` `uint16_t` into a device-local buffer → `vkCmdCopyBuffer` to a 3-slot `HOST_CACHED` staging buffer.
- **Zero-stall harvest:** On a lightweight DXVK helper thread (or non-blocking fence poll at `Flush`/`Submit`), once the staging buffer copy completes, write into the SHM ring slot using the seqlock protocol (§4.1) and send the 24-byte Winsock2 UDP ping to `127.0.0.1:9022`. Never call unbounded blocking `vkWaitForFences` on the game's D3D11 immediate-context thread.

### 6.4 VRChat EasyAntiCheat (EAC) Considerations & Rollback Safety

(See §6.5 for what was actually implemented.)

- **Architecture reality:** Like community DXVK foveated-rendering patches (`dxvk-steam-frame-dfr`), this patch lives purely inside Proton's `d3d11.dll` graphics translation layer — it performs **no DLL injection into `VRChat.exe`**, **no reading/writing of game process memory**, and **no hooking of EAC or Unity engine binaries**.
- **Measured (user, 2026-12-19):** VRChat running with the modified DXVK from `vrchat-dfr-linux` does **not** trigger EAC. The intermediate step of testing on a non-EAC DX11 VR app is therefore dropped: the patch is developed and tested **directly in VRChat**.
- **Residual risk:** Future EAC updates could theoretically verify hashes of `d3d11.dll` or inspect unexpected sockets/SHM behavior. Re-check after VRChat / EAC updates.
- **Validation & rollback protocol:**
  1. Validate the entire WiVRn server `external_depth_receiver` → Stage 2 → Quest 3 pipeline first with the **standalone mock producer** (§7). This separates WiVRn bugs from DXVK bugs.
  2. Then test the `vrchat-dfr-linux` DXVK patch directly in VRChat: confirm MSAA SPI capture, Reversed-Z conversion and cbuffer `(nearZ, farZ)` sniffing there.
  3. Rollback: switch the game back to the unmodified Proton build (the `-dfr` copy is separate), and/or disable `"external-depth"` in `config.json`, which returns the WiVRn server to baseline behavior immediately.

### 6.5 Implementation (2026-12-19)

Implemented in `vrchat-dfr-linux` as `patches/dxvk/0003-dxvk-Add-WiVRn-depth-export-sources.patch` and `0004-dxvk-Hook-WiVRn-depth-export-into-rendering.patch` (on top of the gaze VRS patches, DXVK v3.1.1-163). Full description: `docs/wivrn-depth-export.md` in that repo. Differences from the design above:

- **Hook level:** Vulkan backend (`DxvkContext`), like gaze VRS, not D3D11 `OMSetRenderTargets`. Candidate = render pass whose colour target 0 has `DXVK_WIVRN_DEPTH_FMT` (default 97, RGBA16F, the VRChat scene pass), has depth, is ≥ 1024 px wide and is side-by-side (VRChat) or two layers. Largest, then latest, wins.
- **Trigger:** `D3D11VkInterop::FlushRenderingCommands`. Proton's vrclient (`vrclient_x64/vrcompositor_manual.c`, proton_10.0) calls it unconditionally on every `IVRCompositor::Submit`, once per eye. The second flush of a frame finds no new candidate, so one capture per frame.
- **Readback:** the compute shader writes straight into a host-visible storage buffer (cached if available). A worker thread polls the buffer's DXVK use count, then writes the `WVD1` slot under the seqlock and sends the `WVDP` ping. `producer_timestamp_ns` is 0, so the server times frames by the ping.
- **Clip planes:** Tier 2 (cbuffer sniffing) is **not** implemented and is deferred (user decision 2026-12-19): VRChat has a graphics option that forces the near clip to 1 mm, and the default `DXVK_WIVRN_DEPTH_NEAR` is 0.001 to match it (far 1000, which hardly matters). Reversed Z is taken from the pass's depth clear value (Tier 1, simplified).
- **Usage:** with `DXVK_WIVRN_DEPTH=1` all D3D11 depth-stencil textures get `SAMPLED_BIT`.
- **Measured (offscreen probe, RX 7900 XTX, 64×48 output):** 1.0–1.2 ms average, ≤ 6 ms max from recording to publish, no drops.

---

## 7. Standalone Mock Producer Tool (`tools/mock_external_depth.py`)

To allow **100% independent development, profiling, and on-device Quest 3 testing of WiVRn's Stage 3 server receiver WITHOUT needing VRChat or a patched DXVK build**, implement a zero-dependency Python 3 mock producer (`tools/mock_external_depth.py`, mirroring the Python test sender recommended in `PLAN-external-gaze-foveation.md` Stage 2 step 7).

### What the Mock Producer Does
1. Opens `/dev/shm/wivrn_ext_depth` (configurable `--shm-path`) via `mmap`, verifies `server.magic == "WVD1"` and `server.server_active == 1`, and reads `requested_width`, `requested_height`, `requested_precision`, and `active_fps_divider`.
2. Generates a **synthetic stereo 3D depth scene** with known ground-truth geometry (per eye, selectable via `--pattern`):
   - **`boxes` (default):** Background wall at `10.0 m`, mid-ground frame at `3.0 m`, near floating target square at `1.2 m` (with realistic horizontal stereo disparity `dx = IPD * focal / z` between left and right eyes!).
   - **`ramp`:** Smooth horizontal/vertical linear depth gradient from `0.5 m` to `50.0 m` (ideal for verifying `d16_log_depth` quantization precision and MED predictor compression ratio!).
   - **`flat`:** Constant `2.0 m` plane (should match Stage 1 constant-depth output identically — instant regression sanity check!).
   - **`pulse`:** Alternates between valid frames and `slot_flag_discontinuity` or deliberate pauses (`--drop-every N` / `--stall-ms`) to test WiVRn staleness rejection, `FRAME_SKIP_BIT`, and `timeout-ms` recovery!
3. Encodes depth using the exact `d16_log_depth` formula (`near_z = 0.05`, `far_z = 1000.0`, `precision_bits = requested_precision`), writes into the 4-slot SHM ring with the seqlock protocol (`state_seq` odd → write → even → update `latest_slot` / `latest_frame_seq`), and sends the 24-byte `"WVDP"` UDP ping to `127.0.0.1:9022` at `--fps 45` (or `60`).
4. Prints live diagnostics every 2 seconds (send FPS, echoed `server_frame_id`, SHM write time).

### Verification Matrix Using the Mock Producer
1. **Unit / Loopback Test (No HMD required):** Run `wivrn-server` with `"external-depth": {"enabled": true}` + `tools/mock_external_depth.py --pattern boxes --fps 45` → confirm `U_LOG_D` reports ~45 frames/s, age `< 2 ms`, zero torn reads, and clean timeout message 200 ms after `Ctrl+C`.
2. **Quest 3 End-to-End Test (Before DXVK exists!):** Connect Quest 3 at 45→90 Hz with a simple non-depth OpenXR test scene + `mock_external_depth.py --pattern boxes` → translate head left/right and confirm near (`1.2 m`) box shifts faster than mid (`3.0 m`) and far (`10.0 m`) regions!
3. **Priority Test:** Run an OpenXR app that *does* submit native `XR_KHR_composition_layer_depth` while `mock_external_depth.py` is also running → confirm WiVRn prioritizes native OpenXR depth and ignores mock external depth until the native app closes.

---

## 8. File-by-File Implementation Plan (Stage 3)

| Step | Location | Action |
|---|---|---|
| **1. Server config & docs** | `server/driver/configuration.{h,cpp}`, `docs/configuration.md` | Add `external_depth` config block (`enabled`, `shm-path`, `udp-port`, `unix-socket`, `max-frame-age-ms`, `timeout-ms`), default disabled. Document binary `WVD1` SHM + `WVDP` UDP protocol in `docs/configuration.md`. |
| **2. Server IPC receiver** | `server/driver/external_depth_ipc.h`, `server/driver/external_depth.{h,cpp}`, `server/CMakeLists.txt` | Implement `external_depth_receiver`: `/dev/shm` create/verify/`flock`/`mmap`, `std::jthread` loopback UDP listener (`127.0.0.1:9022`) recording `rx_monotonic_ns` + 5-second debug stats (exact pattern of `external_gaze.cpp`), lock-free seqlock `try_acquire_frame()`, and clean shutdown. |
| **3. Session & compositor wiring** | `server/driver/wivrn_session.{h,cpp}`, `server/compositor/compositor.{h,cpp}` | Own `std::optional<external_depth_receiver>` in `wivrn_session`; propagate `fps_divider` changes to SHM `server_control_t`; wire Priority 1 (native OpenXR) > Priority 2 (`external_depth_receiver` → `depth_capture::submit_cpu_depth()`) > Priority 3 (fallback/discontinuity) in `compositor::layer_commit()`. |
| **4. Mock producer & server verification** | `tools/mock_external_depth.py` | Implement standalone Python mock producer (`boxes`, `ramp`, `flat`, `pulse` patterns) and execute the 3-step verification matrix above on `build-server` + Quest 3. |
| **5. DXVK patch (external repo)** | `/home/yuzu/项目/vrchat-dfr-linux`: new patches in `patches/dxvk/` against the `dxvk/` submodule (`src/d3d11/`, `src/dxvk/`, `src/dxvk/shaders/dxvk_wivrn_depth_downsample.comp`) | Implement main stereo DSV heuristic (SPI `Texture2DArray[2]` + MSAA `2x/4x/8x` + Multi-Pass fallback), 3-tier `(nearZ, farZ, reversed_z)` extraction, compute downsample + non-blocking staging readback, and `Z:\dev\shm\wivrn_ext_depth` + `127.0.0.1:9022` publisher. Reuse the existing gaze SHM code and VRChat scene-pass detection (§6). Test directly in VRChat (§6.4). |
