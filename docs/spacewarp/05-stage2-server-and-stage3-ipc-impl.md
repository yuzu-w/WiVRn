# Stage 2 Server Depth Capture, `spacewarp_codec`, and Stage 3 `external_depth` IPC Implementation

- **Status:** `DONE` (builds & automated unit/integration tests verified; awaiting Wave 3 network packet wiring)
- **Date:** 2026-12-19
- **Author:** `server-proto-arch`
- **Base Commit:** `f3c19410` (`main`)
- **Blueprints Implemented:**
  - `docs/spacewarp/02-stage2-server-protocol-design.md` (server capture + cross-platform codec halves)
  - `docs/spacewarp/03-stage3-dxvk-ipc-design.md` (server SHM/UDP sidecar receiver + mock producer)

---

## 1. Scope & Boundary Compliance

Implemented all **Wave 2** server-side and cross-platform common components without modifying any network protocol struct or client UI/renderer file (preserving binary compatibility with `xr-spacewarp-arch`'s parallel Stage 1 work):

### Files Created
| File | Role |
| :--- | :--- |
| `common/spacewarp_codec.h` | Cross-platform depth quantization, clip-plane normalization, MED+ZigZag+byte-split codec API |
| `common/spacewarp_codec.cpp` | Reusable-state `zlib_med_bs` (raw deflate level 1 via `ZLIB::ZLIB`), `none`, and `#ifdef WIVRN_HAVE_LZ4` `lz4_med_bs` implementation |
| `server/compositor/shaders/depth_downsample.comp` | Vulkan compute shader: linear-space 4×4 strided foreground-min / center-nearest depth downsample + unified standard/reversed-Z, finite/infinite farZ linearization + 2×u16 packing |
| `server/compositor/depth_capture.h` | Triple-buffered async GPU readback, CPU external-depth ingress, discontinuity emitter, and Wave 3 `depth_sink_fn` interface |
| `server/compositor/depth_capture.cpp` | Vulkan compute + `vkCmdCopyBuffer` staging pipeline, dual timeline semaphores (`compute_sem` + `copy_sem`), dedicated `sender_thread` |
| `server/driver/external_depth.h` | `WVD1` lock-free 4-slot seqlock SHM layout + `WVDP` loopback UDP packet + `external_depth_receiver` API |
| `server/driver/external_depth.cpp` | `/dev/shm/wivrn_ext_depth` (`0600`) reader with `acquire` fence between payload copy & closing seqlock read, `(s+3)%4` fallback, PID restart detection, optional `127.0.0.1:9022` UDP listener |
| `tools/mock_external_depth.py` | Standalone Stage 3 Python producer (`boxes`, `ramp`, `flat`, `pulse` stereo depth patterns, `WVD1` SHM + `WVDP` UDP) |
| `tests/test_spacewarp_codec.cpp` | Unit assertions (clip normalization, quantization/expansion, bit-exact 10/12/14/16-bit roundtrip, adversarial error resilience) + host CPU throughput benchmarks |
| `tests/test_external_depth.cpp` | End-to-end integration test (`mock_external_depth.py` + `external_depth_receiver` + `spacewarp_codec`), stale/corrupt/fallback/duplicate/timeout tests, and concurrent lock-free seqlock stress test |

### Files Modified
| File | Change Summary |
| :--- | :--- |
| `common/CMakeLists.txt` | Added `find_package(ZLIB REQUIRED)`, added `spacewarp_codec.cpp` to `wivrn-common`, linked `PRIVATE ZLIB::ZLIB`, and added automatic detection of optional `external/lz4/lz4.{c,h}` (`wivrn-lz4` + `WIVRN_HAVE_LZ4=1`) |
| `server/CMakeLists.txt` | Flipped `XRT_FEATURE_OPENXR_LAYER_DEPTH` from `OFF` to `ON` (line 55); registered `compositor/depth_capture.cpp`, `driver/external_depth.cpp`, and `compositor/shaders/depth_downsample.comp` |
| `server/compositor/compositor.h` | Added `std::shared_ptr<depth_capture> depth_cap`, `std::optional<external_depth_receiver> external_depth`, `mutable std::mutex depth_mutex`, and Wave 3 hooks `configure_spacewarp_depth()`, `set_depth_sink()`, `has_depth_capture()` |
| `server/compositor/compositor.cpp` | Extracted `XRT_LAYER_PROJECTION_DEPTH` views/clip planes on both single-layer fast-path and multi-layer squasher path (with FOV/pose alignment check), wired Priority 1 > Priority 2 > Priority 3 routing **after** color submit & encoder kickoff and **before** `comp_frame_clear_locked(&frame.rendering)`, added dual-semaphore wait `{*sem, depth_compute_sem}` with `shared_ptr` lifetime pin across `waitSemaphores` |
| `server/driver/configuration.h` | Added `configuration::external_depth` (`enabled`, `shm_path`, `udp_port`, `max_frame_age`, `timeout`) |
| `server/driver/configuration.cpp` | Parsed `"external-depth"` JSON block + `WIVRN_DEPTH_SHM_PATH` environment override |

### Untouched Boundary Files (Reserved for Wave 3 / Parallel Stage 1)
- `common/wivrn_packets.h` — untouched (protocol hash unchanged).
- `server/driver/wivrn_session.{h,cpp}` — untouched.
- `client/*` — untouched by this agent.

---

## 2. Public APIs Ready for Wave 3 Protocol Wiring

### 2.1 `common/spacewarp_codec.h` (Shared by Server & Client)
```cpp
namespace wivrn {

enum class spacewarp_depth_format : uint8_t {
    d16_unorm_standard = 0, // Standard forward-Z [0,1] (0=near_z, max=far_z)
    d16_log_depth      = 1, // u = log2(z / near_z) / log2(far_z / near_z)
};

enum class spacewarp_compression : uint8_t {
    none        = 0, // Raw little-endian planar uint16_t [Eye0][Eye1]
    lz4_med_bs  = 1, // MED + ZigZag + Hi/Lo SBS split + LZ4 (auto-enabled if external/lz4 present)
    zlib_med_bs = 2, // MED + ZigZag + Hi/Lo SBS split + raw deflate level 1 (always available)
};

enum spacewarp_flags : uint8_t {
    spacewarp_flag_discontinuity = 1u << 0,
    spacewarp_flag_has_mv        = 1u << 1,
    spacewarp_flag_external_src  = 1u << 2,
    spacewarp_flag_infinite_far  = 1u << 3,
};

bool spacewarp_compression_supported(spacewarp_compression compression) noexcept;
spacewarp_compression spacewarp_default_compression() noexcept;

spacewarp_clip_planes normalize_spacewarp_clip_planes(
    const std::array<float, 2> & in_near_z,
    const std::array<float, 2> & in_far_z,
    const std::array<float, 2> & in_min_depth = {0.0f, 0.0f},
    const std::array<float, 2> & in_max_depth = {1.0f, 1.0f}) noexcept;

bool spacewarp_encode_depth(
    spacewarp_codec_context & ctx,
    std::span<const uint16_t> planar_stereo,
    uint16_t width, uint16_t height, uint8_t precision_bits,
    spacewarp_compression compression,
    std::vector<uint8_t> & out_compressed,
    uint32_t & out_uncompressed_size);

bool spacewarp_decode_depth(
    spacewarp_codec_context & ctx,
    std::span<const uint8_t> compressed,
    uint32_t expected_uncompressed_size,
    uint16_t width, uint16_t height, uint8_t precision_bits,
    spacewarp_compression compression,
    bool expand_to_unorm16, // true => [0..65535] R16_UNORM ready for Vulkan upload
    std::vector<uint16_t> & out_planar_stereo);

}
```
- **Zero per-frame heap allocations** in steady state when reusing a per-thread `spacewarp_codec_context`.
- Portable across Linux GCC (`x86_64`, `zlib-ng`) and Android NDK Clang (`arm64-v8a`, NDK `libz`).

### 2.2 `server/compositor/depth_capture.h` & `server/compositor/compositor.h`
```cpp
struct encoded_depth_frame {
    uint64_t frame_idx;
    uint16_t width, height;
    std::array<float, 2> near_z;
    std::array<float, 2> far_z;
    uint32_t uncompressed_size;
    spacewarp_depth_format depth_format;
    spacewarp_compression compression;
    uint8_t precision_bits;
    uint8_t flags; // wivrn::spacewarp_flags bitmask
    std::span<const uint8_t> compressed_payload; // valid during sink callback
};

using depth_sink_fn = std::function<void(const encoded_depth_frame &)>;

// On wivrn::compositor:
void configure_spacewarp_depth(uint16_t width, uint16_t height, depth_sink_fn sink = {});
void set_depth_sink(depth_sink_fn sink);
bool has_depth_capture() const;
```
- **Wave 3 wiring in `wivrn_session.cpp`:**
  1. When `from_headset::headset_info_packet` carries `std::optional<space_warp_description> space_warp` (populated when `XR_FB_space_warp` is supported, per `02-stage2-server-protocol-design.md` §3.2), call `comp_target->configure_spacewarp_depth(w, h, sink)` (or `set_depth_sink(sink)` if already initialized by config).
  2. The `sink` lambda runs on `depth_capture`'s dedicated `sender_thread` (never blocking the Vulkan compositor or video encoder threads). Inside `sink`, shard `f.compressed_payload` into `to_headset::spacewarp_data_shard` packets (`max_payload_size = 1360`, or a single discontinuity-only packet with `total_shards = 1`, `shard_idx = 0`, `uncompressed_size = 0`, `payload = {}` when `f.flags & spacewarp_flag_discontinuity` and `f.compressed_payload.empty()`, per `02-stage2-server-protocol-design.md` §3.3) and call `connection->send_stream(shard)`.
  3. On the client side, reassemble shards keyed by `frame_idx`, call `wivrn::spacewarp_decode_depth(ctx, ..., /*expand_to_unorm16=*/true, pixels)`, and upload the planar stereo `[Eye0][Eye1]` `R16_UNORM` buffer to the Stage 1 SpaceWarp depth image (`client/scenes/stream_spacewarp.{h,cpp}`).

### 2.3 Depth Capture Ordering & Zero-Stall Guarantees
- **Video-first ordering:** `depth_capture::submit_native_depth()` is submitted **after** `vk.queue.queue.submit2()` for color squasher+foveation and **after** `encoder->present_image()` + `encode_request.notify_all()` (0 µs added to video encode launch).
- **Safe Monado swapchain lifetime:** Depth submission executes **before** `comp_frame_clear_locked(&frame.rendering)`, and `layer_commit()` waits on `{*sem, depth_compute_sem}` so the compute shader finishes reading the app's `XRT_LAYER_PROJECTION_DEPTH` image before Monado releases it. The PCIe/DMA staging copy (`copy_sem`) and CPU compression run completely asynchronously on `sender_thread`.
- **Thread-safe live reconfiguration:** `compositor::depth_cap` is stored as `std::shared_ptr<depth_capture>` behind `mutable std::mutex depth_mutex`. `layer_commit()` pins a local `active_depth_cap` copy across `vk.device.waitSemaphores(...)`, and `configure_spacewarp_depth()` destroys any previous instance outside `depth_mutex`.
- **Priority Arbitration:**
  1. **Priority 1:** Native OpenXR `XRT_LAYER_PROJECTION_DEPTH` (checked for pose/FOV alignment when multi-layer squasher runs; misaligned depth emits discontinuity).
  2. **Priority 2:** Stage 3 `external_depth_receiver` (`/dev/shm/wivrn_ext_depth` + optional `127.0.0.1:9022` UDP ping).
  3. **Priority 3:** Discontinuity fallback (`spacewarp_flag_discontinuity`) on source switch, timeout, stale/torn frame, or when `fps_divider == 1` disables SpaceWarp.

### 2.4 Configuration & Runtime Environment Controls
Server config JSON (`~/.config/wivrn/config.json`):
```json
{
  "external-depth": {
    "enabled": true,
    "shm-path": "/dev/shm/wivrn_ext_depth",
    "udp-port": 9022,
    "max-frame-age-ms": 35,
    "timeout-ms": 200
  }
}
```
Environment overrides:
- `WIVRN_DEPTH_SHM_PATH` — overrides `external-depth.shm-path`.
- `WIVRN_FORCE_DEPTH_CAPTURE=1` — initializes `depth_capture` at compositor startup even when `fps_divider == 1` (useful for testing/profiling without a SpaceWarp headset attached).
- `WIVRN_SPACEWARP_LOG_DEPTH=1` — attaches a debug logging sink when no Wave 3 network sink is installed yet.
- `WIVRN_SPACEWARP_MAX_DEPTH_DIM=<64..1024>` — caps per-eye depth dimension (default `384`).
- `WIVRN_SPACEWARP_DEPTH_PRECISION=<10..16>` — depth quantization bit depth (default `12`).
- `WIVRN_SPACEWARP_DEPTH_FORMAT=standard|log` — overrides depth encoding format (default `log`).
- `WIVRN_SPACEWARP_DEPTH_FILTER=nearest|min` — switches shader between center-nearest and 4×4 strided foreground-min (default `min`).
- `WIVRN_SPACEWARP_DEPTH_COMPRESSION=zlib|lz4|none` — overrides codec backend.

---

## 3. Optional LZ4 Drop-In Instructions

Because Android NDK 29 ships `zlib` (`ZLIB::ZLIB`) out of the box but does not bundle `lz4`, `zlib_med_bs` is enabled everywhere with zero new external dependencies.

To additionally enable `spacewarp_compression::lz4_med_bs` on **both** Linux server and Android client:
1. Drop upstream single-file `lz4.c` and `lz4.h` (BSD-2-Clause, v1.10.0+) into `external/lz4/lz4.c` and `external/lz4/lz4.h`.
2. Re-run CMake configure (`build-server`, `build-client`, and Gradle/Android).
3. `common/CMakeLists.txt` automatically detects both files, builds static target `wivrn-lz4` with `-O3 -w`, links it privately into `wivrn-common`, and defines `WIVRN_HAVE_LZ4=1`.
4. `spacewarp_compression_supported(spacewarp_compression::lz4_med_bs)` returns `true` and `spacewarp_default_compression()` switches to `lz4_med_bs` automatically; `zlib_med_bs` remains supported for backward compatibility.

---

## 4. Build & Test Verification Results

### 4.1 Compilation Verification (`WIVRN_WERROR=ON` across all 4 build trees)
| Build Target | Command | Result |
| :--- | :--- | :--- |
| Linux Server (full, incl. Monado `FEATURE_OPENXR_LAYER_DEPTH=ON`, `depth_downsample.spv`, `wivrn-server`) | `cmake --build build-server` | **PASS** (exit 0; 0 errors/warnings in WiVRn targets; `depth_downsample.spv` = 15,237 B) |
| Linux Client `wivrn-common` | `cmake --build build-client --target wivrn-common` | **PASS** (exit 0; `spacewarp_codec.cpp.o` verified in `libwivrn-common.a`) |
| Android NDK `arm64-v8a` RelWithDebInfo `wivrn-common` | `/home/yuzu/Android/Sdk/cmake/3.31.5/bin/ninja -C .cxx/RelWithDebInfo/4u1im2a3/arm64-v8a wivrn-common` | **PASS** (exit 0; `spacewarp_codec.cpp.o` verified in `libwivrn-common.a`) |
| Android NDK `arm64-v8a` Debug `wivrn-common` | `/home/yuzu/Android/Sdk/cmake/3.31.5/bin/ninja -C .cxx/Debug/176o5b2l/arm64-v8a wivrn-common` | **PASS** (exit 0; `spacewarp_codec.cpp.o` verified in `libwivrn-common.a`) |
| Mock Producer Syntax & CLI | `python3 -m py_compile tools/mock_external_depth.py && python3 tools/mock_external_depth.py --help` | **PASS** (exit 0) |

### 4.2 `tests/test_spacewarp_codec.cpp` — Unit Tests & Real Benchmarks
Command:
```bash
g++ -std=c++23 -O2 -Wall -Wextra -Wpedantic -Wundef -Werror \
  -Icommon tests/test_spacewarp_codec.cpp common/spacewarp_codec.cpp -lz \
  -o /tmp/test_spacewarp_codec && /tmp/test_spacewarp_codec
```
Result: **ALL spacewarp_codec unit assertions PASSED** (clip normalization incl. Reversed-Z/infinite-far/NaN rejection, `< 0.2%` log-depth relative accuracy across `[0.05m, 1000m]`, bit-exact roundtrip for 10/12/14/16-bit and `none`/`zlib_med_bs`, edge patterns all-zero/all-max/checkerboard/random, truncated/corrupt/oversized stream rejection).

Measured host CPU benchmarks (`zlib_med_bs`, raw deflate level 1, 40 iterations per scene, stereo packed `2 × W × H × 2 B`):

| Scene | Per-Eye Res & Bits | Raw Size | Compressed | Ratio | Shards (1360 B) | Mbps @45fps | Mbps @60fps | Encode | Decode |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| `room_384_12b` | 384×384 12-bit | 589,824 B | 11,787 B | 50.04× | 9 | 4.24 | 5.66 | 0.37 ms | 0.38 ms |
| `room_384_16b` | 384×384 16-bit | 589,824 B | 14,298 B | 41.25× | 11 | 5.15 | 6.86 | 0.36 ms | 0.40 ms |
| `vr_crowd_384_12b` (24 overlapping curved objects) | 384×384 12-bit | 589,824 B | 49,898 B | 11.82× | 37 | 17.96 | 23.95 | 0.63 ms | 0.56 ms |
| `noisy_worst_384_12b` (adversarial per-pixel random jitter + spikes) | 384×384 12-bit | 589,824 B | 224,194 B | 2.63× | 165 | 80.71 | 107.61 | 2.14 ms | 1.45 ms |
| `room_256_12b` | 256×256 12-bit | 262,144 B | 5,934 B | 44.18× | 5 | 2.14 | 2.85 | 0.16 ms | 0.16 ms |

### 4.3 `tests/test_external_depth.cpp` — IPC Sidecar & Mock Producer Integration Tests
Command:
```bash
g++ -std=c++23 -O2 -Wall -Wextra -Wpedantic -Werror \
  -Iserver -Icommon \
  -isystem build-server/_deps/monado-src/src/xrt/include \
  -isystem build-server/_deps/monado-src/src/xrt/auxiliary \
  -isystem build-server/_deps/monado-build/src/xrt/include \
  tests/test_external_depth.cpp server/driver/external_depth.cpp common/spacewarp_codec.cpp \
  build-server/_deps/monado-build/src/xrt/auxiliary/os/libaux_os.a \
  build-server/_deps/monado-build/src/xrt/auxiliary/util/libaux_util.a \
  -lz -lpthread -o /tmp/test_external_depth && /tmp/test_external_depth
```
Result (**PASS**, exit 0):
- `[PASS]` `mock_external_depth.py` end-to-end integration: 7 valid frames + 1 discontinuity marker verified through `WVD1` SHM + `WVDP` UDP + bit-exact `spacewarp_codec` roundtrip.
- `[PASS]` Stale timestamp rejection, corrupt/zero payload rejection, busy-slot `(s+3)%4` fallback with metadata re-validation, duplicate sequence suppression, and producer timeout (`acquire_status::timed_out`) across idle, corrupt-header, and mid-write-crash rejection paths verified.
- `[PASS]` Concurrent lock-free seqlock stress test: `250/1891` frames read under maximum writer contention verified 100% tear-free (zero torn pixels across 524 KB/frame snapshots).

---

## 5. Recovery & Wave 3 Handoff Notes

If continuing in a fresh session for Wave 3 (end-to-end protocol wiring):
1. Do **not** revert `server/CMakeLists.txt` line 55 (`XRT_FEATURE_OPENXR_LAYER_DEPTH ON`) — Monado requires it to advertise `XR_KHR_composition_layer_depth` to OpenXR applications.
2. Add `std::optional<space_warp_description> space_warp` to `from_headset::headset_info_packet` and `to_headset::spacewarp_data_shard` to `common/wivrn_packets.h` per `docs/spacewarp/02-stage2-server-protocol-design.md` §3.2–3.3 (both client and server will rebuild cleanly with matching Boost.PFR `protocol_version`).
3. Wire `compositor::configure_spacewarp_depth()` / `set_depth_sink()` inside `server/driver/wivrn_session.cpp`, and wire client-side `spacewarp_data_shard` reassembly + `spacewarp_decode_depth()` into `client/scenes/stream.{h,cpp}` & `client/scenes/stream_spacewarp.{h,cpp}`.
4. Re-verify both Linux (`build-server`, `build-client`) and Android (`assembleDebug` / `.cxx/*/arm64-v8a`) builds, plus `tools/mock_external_depth.py` live streaming smoke test with `WIVRN_FORCE_DEPTH_CAPTURE=1`.
