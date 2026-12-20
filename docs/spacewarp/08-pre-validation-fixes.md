# WiVRn SpaceWarp — Pre-Validation Fixes (External Depth Sync & `out_near_z` Precision)

> **Author:** `wivrn-sync-fix`
> **Date:** `2026-12-19`
> **Workspace:** `/home/yuzu/Android/WiVRn` (`main` @ `f3c19410`, uncommitted working tree)
> **Pre-existing staged baseline (`client/scenes/stream.{h,cpp}`):** preserved byte-for-byte (`git diff --cached | sha256sum` = `c71ea2291b829463dd076d1f9ba6923274b7af651c5e9f50311720d97154ab98`)
> **Protocol:** `wivrn::protocol_version = 0xb04c9192c73e9108` (unchanged)

---

## 1. Summary of Pre-Validation Fixes

Two pre-validation defects were fixed in WiVRn prior to Quest 3 + VRChat on-device testing:

1. **Eliminated 1-frame (~22 ms @ 45 fps) external-depth synchronization lag** (`server/driver/external_depth.{h,cpp}`, `server/compositor/compositor.cpp`, `tests/test_external_depth.cpp`):
   - **Root cause:** DXVK's `D3D11VkInterop::FlushRenderingCommands()` waits only for CPU `vkQueueSubmit`, not GPU completion of Frame N + `dxvk_wivrn_depth.comp`. Previously, `compositor::layer_commit()` called `external_depth->try_acquire_frame()` *before* `vk.device.waitSemaphores(*sem)` (~0.3 ms after CPU submit), so SHM still held Frame N−1 and WiVRn consistently paired Frame N color/pose with Frame N−1 depth.
   - **Fix:** Added condvar-assisted bounded wait `external_depth_receiver::wait_and_try_acquire_frame()` (immediate `< 100 µs` wakeup on `WVDP` UDP pings, `250 µs` bounded poll in SHM-only mode, `0 µs` immediate return when no producer is active) and deferred Priority 2 (`external_depth`) acquisition in `compositor::layer_commit()` until **after** `vk.device.waitSemaphores(*sem)` completes.
2. **Refined client OpenXR Depth Swapchain `out_near_z` Standard-Z precision** (`client/scenes/stream_spacewarp.cpp`):
   - **Root cause:** VRChat's forced 1 mm near-clip (`enc_near_z = 0.001 m`) previously clamped `out_near_z` to `0.005 m` across all depth formats, wasting far-depth Standard-Z precision on D32F/D24/D16 swapchains.
   - **Fix:** Raised `min_out_near` strictly for the output OpenXR Depth Swapchain (`cur_near_z[v]` / `out_near_z`) to `0.05f` on `D16_UNORM` and `0.02f` on `D32F`/`D24`, giving **4×–10×** better far-depth precision while leaving `enc_near_z = real_depth->near_z[view]` (e.g. `0.001 m`) completely untouched so `spacewarp_depth.frag.glsl` decodes exact meters.

---

## 2. Exact Code Changes

### 2.1 `server/driver/external_depth.h`
- Included `<condition_variable>` and `<mutex>` (lines 23–31).
- Kept `try_acquire_frame(int64_t now_ns, uint64_t prev_server_frame_id, acquired_frame & out)` completely unchanged for backwards compatibility (line 195).
- Declared `wait_and_try_acquire_frame(uint64_t prev_server_frame_id, std::chrono::microseconds max_wait, acquired_frame & out)` (lines 201–204).
- Added private sync members `udp_cv_mutex`, `udp_cv`, `udp_notify_gen`, and `udp_stopping`, ordered **before** `std::jthread udp_thread` so member destruction order always destroys `udp_thread` before `slot_rx` and the condition variable (lines 223–235).

### 2.2 `server/driver/external_depth.cpp`
- **`~external_depth_receiver()` (lines 149–160):** Sets `udp_stopping = true` under `udp_cv_mutex` and calls `udp_cv.notify_all()` before `udp_thread.request_stop()` and `udp_thread.join()`.
- **`run_udp()` (lines 461–469):** After accepting a valid `WVDP` ping and storing `slot_rx[pkt.slot_idx]` (`monotonic_ns` + `frame_seq` release), increments `udp_notify_gen` under `udp_cv_mutex` and calls `udp_cv.notify_all()`.
- **`wait_and_try_acquire_frame()` (lines 381–431):**
  1. Snapshots `seen_gen = udp_notify_gen` under `udp_cv_mutex` *before* the initial `try_acquire_frame()` call, eliminating lost wakeups if a UDP ping lands concurrently with the first SHM check.
  2. Calls `try_acquire_frame(os_monotonic_get_ns(), prev_server_frame_id, out)`.
  3. Immediately returns if `st != acquire_status::no_new_frame`, or `max_wait <= 0`, or neither `producer_active` nor valid SHM producer state (`producer_magic == kShmMagic && latest_frame_seq > 0`) holds (**zero wait** when no external producer is active).
  4. Loops until `steady_clock::now() >= deadline`, waiting on `udp_cv.wait_for(lk, min(250us, remaining), predicate)` where the predicate wakes immediately on `udp_notify_gen != seen_gen || udp_stopping`. Updates `seen_gen = udp_notify_gen`, re-calls `try_acquire_frame(os_monotonic_get_ns(), prev_server_frame_id, out)`, and returns as soon as `st != acquire_status::no_new_frame`.

### 2.3 `server/compositor/compositor.cpp`
- **Before `comp_frame_clear_locked(&frame.rendering)` (lines 581–640):**
  - Captures `const uint64_t cur_frame_id = images[i].frame_index;` and (under `depth_mutex`) captures `prev_compositor_frame_id = last_compositor_frame_id;` before advancing `last_compositor_frame_id = cur_frame_id;`.
  - Preserves `external_depth->update_server_state(cur_frame_id, now_ns, fps_div)` and Priority 1 (`native_depth` / `native_depth_misaligned`) before `comp_frame_clear_locked(&frame.rendering)` so Monado still pins native OpenXR depth swapchain images during compute submission.
  - For Priority 2 (`depth_wanted && !native_depth && !native_depth_misaligned && external_depth`), sets `try_external_depth = true` and defers SHM acquisition.
- **After `vk.device.waitSemaphores(*sem, ...)` (lines 653–739):**
  - **Timeout path (`vk::Result::eTimeout`, lines 661–666):** If `try_external_depth`, locks `depth_mutex` and submits a discontinuity marker (`spacewarp_flag_external_src`) when `depth_cap && last_depth_source == depth_source_kind::external_ipc`.
  - **Success path (lines 687–738):** If `try_external_depth`, re-acquires `depth_mutex`, re-verifies `depth_cap and external_depth`, and calls `external_depth->wait_and_try_acquire_frame(prev_compositor_frame_id, std::chrono::microseconds(2500), ext_depth_scratch)`.
    - `ok` → submits `submit_discontinuity` (if `discontinuity_only`) or `submit_cpu_depth` (adding `spacewarp_flag_discontinuity` on source transition) and sets `last_depth_source = external_ipc`.
    - `timed_out` → emits discontinuity and resets `last_depth_source = none`.
    - `stale_or_torn` / `no_new_frame` while `last_depth_source == external_ipc` → emits discontinuity for `cur_frame_id`.
    - `no_producer` while `last_depth_source != none` (e.g. native depth app exited while external receiver is enabled but idle) → emits discontinuity and resets `last_depth_source = none`.

### 2.4 `client/scenes/stream_spacewarp.cpp`
- **Lines 998–1022 (`stream_spacewarp::record()`):**
  - Replaced hardcoded `0.005f` floor for `default_near` and `cur_near_z[v]` with:
    ```cpp
    const float min_out_near = (depth_format_ == vk::Format::eD16Unorm) ? 0.05f : 0.02f;
    ```
  - Line 1158 remains **100% unchanged**:
    ```cpp
    depth_slot
            ? glm::vec4(zn, zf, real_depth->near_z[view], real_depth->far_z[view])
            : glm::vec4(zn, zf, clamped_const_d, std::log2(zf / zn));
    ```
    so `spacewarp_depth.frag.glsl` still decodes exact linear meters using `enc_near_z = real_depth->near_z[view]` (`0.001 m` for VRChat) before clamping into `[out_near_z, out_far_z]`.

### 2.5 `tests/test_external_depth.cpp`
- Added `send_udp_ping()` and `test_wait_and_try_acquire()` (lines 344–493) verifying:
  - **(a)** UDP-notified mode (`udp_port = 19023`): wakes promptly via `udp_cv` when a producer writes SHM + `WVDP` ping ~1.5 ms later, acquiring the exact new frame (`seq = 2`), plus bounded timeout verification (`2 ms`) and zero-wait (`max_wait = 0`) verification.
  - **(b)** No-producer mode: returns `acquire_status::no_producer` immediately (`< 1 ms`, measured `0 µs`).
  - **(c)** SHM-only mode (`udp_port = 0`): returns `no_producer` immediately when idle, then bounded `250 µs` poll acquires a frame written ~1 ms later (`seq = 2`).

---

## 3. Lock, Lifetime, Latency & Precision Analysis

### 3.1 Video Encoder Latency: 0 µs Added
- `compositor::layer_commit()` submits color squasher + foveation at line 551, submits to all video encoders at lines 562–570, and wakes `encoder_thread` (`encode_request.exchange(i); encode_request.notify_all();`) at lines 572–573.
- `compositor::encoder_work()` (lines 791–822) **never** touches `depth_mutex` or `external_depth`.
- Deferring `external_depth` acquisition to after `vk.device.waitSemaphores(*sem)` therefore adds **0 µs** to video encoding latency while allowing Frame N GPU rendering + DXVK's `dxvk_wivrn_depth.comp` to finish before SHM acquisition.

### 3.2 Lock Ordering & Shutdown Safety
- All `depth_mutex` holders in the codebase were audited:
  - `compositor::layer_commit()` (Monado compositor thread)
  - `compositor::configure_spacewarp_depth()`, `disable_spacewarp_depth()`, `set_depth_sink()`, `has_depth_capture()` (session control/settings thread)
  - `compositor::~compositor()` (teardown after compositor stops)
- Lock hierarchy is strictly acyclic:
  - `depth_mutex` → `external_depth_receiver::udp_cv_mutex` (leaf lock, never calls external code or acquires `depth_mutex`)
  - `depth_mutex` → `depth_capture::queue_mutex` / `sink_mutex` (leaf locks)
  - `external_depth_receiver::run_udp()` acquires only `udp_cv_mutex` (leaf).
- Re-checking `if (depth_cap and external_depth)` under `depth_mutex` after `waitSemaphores()` safely handles concurrent `disable_spacewarp_depth()` / `configure_spacewarp_depth()` calls that ran during the GPU wait.
- In `~external_depth_receiver()`, `udp_stopping = true` + `udp_cv.notify_all()` runs before `udp_thread.request_stop()` / `join()`, preventing any waiter or teardown hang; `udp_thread` is also destroyed before `udp_cv` and `slot_rx`.
- When no external producer is active (`no_producer`), `wait_and_try_acquire_frame()` returns immediately (`0 µs` measured) without entering the wait loop. When a producer is active, the worst-case wait is bounded to `2.5 ms` (`std::chrono::microseconds(2500)`).

### 3.3 Standard-Z Output Precision (`out_near_z`)
For Standard-Z $z_{\text{ndc}} = \frac{z_f (d - z_n)}{d (z_f - z_n)}$, the remaining precision margin at far distance $d \gg z_n$ is $1 - z_{\text{ndc}} \approx \frac{z_n}{d}$:

| Depth Swapchain Format | Old `min_out_near` | New `min_out_near` | `1 - z_ndc` @ 10 m | `1 - z_ndc` @ 50 m | Precision Gain | `enc_near_z` Decode |
|---|---|---|---|---|---|---|
| `D32_SFLOAT` / `D24_UNORM_S8_UINT` (`out_far = 1000 m`) | `0.005 m` | **`0.02 m`** | `0.000495` → **`0.00198`** | `0.000095` → **`0.00038`** | **4×** | Unchanged (`0.001 m` exact) |
| `D16_UNORM` (`out_far = 100 m`) | `0.005 m` | **`0.05 m`** | `0.00045` (29 ULP) → **`0.0045` (295 ULP)** | `0.00005` (3 ULP) → **`0.0005` (33 ULP)** | **10×** | Unchanged (`0.001 m` exact) |

`history.near_z` and `XrCompositionLayerSpaceWarpInfoFB::nearZ` both consume `cur_near_z[view]`, keeping `prev_clip_from_cur_view`, `gl_FragDepth`, and the OpenXR runtime metadata 100% consistent.

---

## 4. Build Verification Matrix

All 5 native build trees were rebuilt cleanly with zero WiVRn errors or warnings:

| Target Tree | `WIVRN_WERROR` | Command | Result | Output Binary (size / mtime) |
|---|---|---|---|---|
| Linux Server | `ON` | `cmake --build build-server` | **PASS** (exit 0, 0 WiVRn warnings; only pre-existing Monado `solarxr_device.c:266` LTO warning) | `build-server/server/wivrn-server` (`161,552,632 B`, `2026-12-19 18:35:40 +0900`; exports `wait_and_try_acquire_frame`) |
| Linux Client | `ON` | `cmake --build build-client` | **PASS** (exit 0, 0 warnings) | `build-client/bin/wivrn` (`189,250,488 B`, `2026-12-19 18:36:00 +0900`) |
| Dashboard + Server | `OFF` (cache) | `cmake --build build-dashboard` | **PASS** (exit 0, 0 warnings) | `build-dashboard/server/wivrn-server` (`196,714,456 B`, `2026-12-19 18:36:08 +0900`; exports `wait_and_try_acquire_frame`) |
| Android Debug (`arm64-v8a`) | `ON` | `/home/yuzu/Android/Sdk/cmake/3.31.5/bin/ninja -C .cxx/Debug/176o5b2l/arm64-v8a` | **PASS** (exit 0, 0 warnings) | `build/intermediates/cxx/Debug/176o5b2l/obj/arm64-v8a/libwivrn.so` (`165,865,016 B`, `2026-12-19 18:36:09 +0900`) |
| Android RelWithDebInfo (`arm64-v8a`) | `ON` | `/home/yuzu/Android/Sdk/cmake/3.31.5/bin/ninja -C .cxx/RelWithDebInfo/4u1im2a3/arm64-v8a` | **PASS** (exit 0, 0 warnings) | `build/intermediates/cxx/RelWithDebInfo/4u1im2a3/obj/arm64-v8a/libwivrn.so` (`104,021,096 B`, `2026-12-19 18:36:17 +0900`) |

---

## 5. Offline Android Debug APK Build

- **Command:**
  ```bash
  ANDROID_HOME=/home/yuzu/Android/Sdk JAVA_HOME=/home/yuzu/.jdks/jbr-21.0.11 ./gradlew assembleDebug --offline
  ```
- **Result:** `BUILD SUCCESSFUL in 11s` (`39 actionable tasks: 6 executed, 33 up-to-date`, including `:configureCMakeDebug[arm64-v8a]`, `:buildCMakeDebug[arm64-v8a]`, `:mergeDebugNativeLibs`, `:stripDebugDebugSymbols`, `:packageDebug`, `:assembleDebug`).
- **APK Path:** `/home/yuzu/Android/WiVRn/build/outputs/apk/debug/WiVRn-debug.apk`
- **Size:** `63,877,893 bytes` (incremental AGP `zipflinger` debug APK; `49,767,667 B` compressed payload across 82 entries)
- **Mtime:** `2026-12-19 18:37:24.253975092 +0900`
- **SHA-256:** `c3eb2302e50c8cf32c91d046b153f581d6efe4645fd1bb919f3eb0856ddfa413`
- **Packaged Native Library Verification:** `lib/arm64-v8a/libwivrn.so` (`14,043,288 B`, CRC `35ec05d4`), embeds `spacewarp_depth.frag` and `XR_FB_space_warp real-depth pipeline ready`.

---

## 6. Unit & Integration Test Results (All Compiled with `-Werror`)

### 6.1 `tests/test_spacewarp_codec.cpp`
```text
ALL spacewarp_codec unit assertions PASSED!

Benchmarks (zlib_med_bs, host CPU):
  room_384_12b           384x384 12b | raw=589824 B -> comp= 11787 B (50.04x,  9 shards) |  4.24 Mbps @45fps ( 5.66 @60fps) | enc= 0.37 ms dec= 0.38 ms
  room_384_16b           384x384 16b | raw=589824 B -> comp= 14298 B (41.25x, 11 shards) |  5.15 Mbps @45fps ( 6.86 @60fps) | enc= 0.43 ms dec= 0.41 ms
  vr_crowd_384_12b       384x384 12b | raw=589824 B -> comp= 49898 B (11.82x, 37 shards) | 17.96 Mbps @45fps (23.95 @60fps) | enc= 0.65 ms dec= 0.55 ms
  noisy_worst_384_12b    384x384 12b | raw=589824 B -> comp=224194 B ( 2.63x, 165 shards) | 80.71 Mbps @45fps (107.61 @60fps) | enc= 2.12 ms dec= 1.49 ms
  room_256_12b           256x256 12b | raw=262144 B -> comp=  5934 B (44.18x,  5 shards) |  2.14 Mbps @45fps ( 2.85 @60fps) | enc= 0.17 ms dec= 0.17 ms
```

### 6.2 `tests/test_external_depth.cpp` (Release `-O2 -Werror` + ASan/UBSan `-fsanitize=address,undefined`)
```text
Running external_depth IPC tests...
  [PASS] mock_external_depth.py integration: 7 valid frames + 1 discontinuity markers verified + codec roundtrip
  [PASS] stale, corrupt, fallback-slot, duplicate, and rejection-path timeout tests verified
  [PASS] concurrent lock-free seqlock stress: 250/4081 frames verified 100% tear-free
  [PASS] wait_and_try_acquire (UDP): no_producer=0us, udp_wake=1535us (seq=2), bounded_timeout=2053us
  [PASS] wait_and_try_acquire (SHM-only): no_producer=0us, shm_poll=1223us (seq=2)
ALL external_depth IPC unit & integration tests PASSED!
```
ASan + UBSan run (`-O1 -g -fsanitize=address,undefined -Werror`):
```text
Running external_depth IPC tests...
  [PASS] mock_external_depth.py integration: 7 valid frames + 1 discontinuity markers verified + codec roundtrip
  [PASS] stale, corrupt, fallback-slot, duplicate, and rejection-path timeout tests verified
  [PASS] concurrent lock-free seqlock stress: 250/756 frames verified 100% tear-free
  [PASS] wait_and_try_acquire (UDP): no_producer=2us, udp_wake=1642us (seq=2), bounded_timeout=2053us
  [PASS] wait_and_try_acquire (SHM-only): no_producer=2us, shm_poll=1213us (seq=2)
ALL external_depth IPC unit & integration tests PASSED!
```
*(End-to-end UDP ping + condvar wakeup + SHM seqlock acquire overhead is ~35 µs above the 1500 µs producer sleep!)*

### 6.3 `tests/test_spacewarp_sharding.cpp`
```text
protocol_version = 0xb04c9192c73e9108 (revision 2)
[PASS] headset_info_packet space_warp round-trip (set/unset/variant)
       shard 0 UDP datagram at max_payload_size=1360: 1412 bytes
[PASS] spacewarp_data_shard round-trip, worst-case datagram 1412 <= 1412 bytes
       size      1 ->   1 shards, max datagram   53 B, recombined OK
       size   1360 ->   1 shards, max datagram 1412 B, recombined OK
       size   1361 ->   2 shards, max datagram 1412 B, recombined OK
       size  12000 ->   9 shards, max datagram 1412 B, recombined OK
       size  50000 ->  37 shards, max datagram 1412 B, recombined OK
[PASS] multi-shard split & recombination (1, 1360, 1361, 12000, 50000 B), TCP single shard, overflow guard
[PASS] discontinuity-only shard (total=1, idx=0, uncompressed_size=0, empty payload, 52 B datagram)
[PASS] headset recommended dimension validation & clamping
ALL spacewarp sharding tests PASSED
```

### 6.4 `tests/test_spacewarp_depth_receiver.cpp`
```text
[PASS] multi-shard in-order reassembly + zlib_med_bs decode (12 shards, 15549 B)
[PASS] out-of-order shards (shuffled, header last-ish) and interleaved frames
[PASS] duplicate UDP shard guard (before counting, and after completion)
[PASS] discontinuity-only shard marker, flagged full frame, flagless empty frame rejected
[warning] SpaceWarp depth: failed to decode frame 1002 (64x64, 8302 B compressed)
[PASS] corrupt shard-0 header rejection (12 cases), missing header, corrupt payload, per-shard consistency
       lz4_med_bs not compiled in: rejection checked in corrupt-header test
[PASS] spacewarp_codec round-trip through the receiver (none multi-shard, zlib TCP single shard)
[PASS] decoded ring eviction (size 8) and pooled frame lifetime
[info] SpaceWarp depth: frame index jumped back from 5000 to 1, resetting receiver
[PASS] stale frame drop, assembly slot eviction, frame index reset
[PASS] worker thread decode, concurrent lookup (480 hits), bounded queue (dropped 0)
ALL spacewarp_depth_receiver tests PASSED
```

---

## 7. Quest 3 Stage 1 Hardware Calibration & `VSnc=2` Pacing Fix (2026-12-19)

### 7.1 Hardware Findings (Quest 3, `192.168.1.48:5555`)
- **Extension / Properties:** `XR_FB_space_warp` (version 2) supported; recommended extent **`420×440`**; negotiated swapchains: **`MV = VK_FORMAT_R16G16B16A16_SFLOAT` (3 images)**, **`Depth = VK_FORMAT_D32_SFLOAT` (3 images)**.
- **MV Sign Calibration (constant depth `2.0 m`, `real=0`, `idle=447`):**
  - `force_skip=1`: jitter disappeared (`VSnc=1`, no `ASW=`), confirming AppSW was active.
  - `mv_flip=32` (zero MV): jittered on any rotation/translation; steady when stationary.
  - `mv_flip=7` (`prev_ndc - cur_ndc`): horizontal became worse, confirming `+dx` sign is correct.
  - `mv_flip=0`: horizontal looked right; vertical jittered.
  - **`mv_flip=2` (`+dx, -dy, +dz`, OpenGL +Y up): confirmed smooth for yaw, pitch, and lateral translation!**
- **`VSnc=2` `DiscardFrame` Root Cause:** Under Quest 3 AppSW (`VSnc=2`), the runtime already throttles `xrWaitFrame()` to half panel rate. Previously, `should_render()` / `late_selection` disabled submission whenever `fps_div > 1`, so any video frame arriving slightly late triggered `FrameSync: DiscardFrame` and dropped output to quarter rate (`Early=23, Stale=11, Tear=1, ASW=72`).

### 7.2 Code Changes
- `client/hmd_traits.h:70`: changed default `spacewarp_mv_flip` from `0` to `2`.
- `client/scenes/stream.{h,cpp}` (staged baseline preserved byte-identically, `c71ea2291b829463dd076d1f9ba6923274b7af651c5e9f50311720d97154ab98`):
  - Added `runtime_half_rate_streak` and `last_runtime_throttled` (reset in `on_focused()`, `sync_fps_divider()` changes, and `!shouldRender` early return).
  - After `fps_div = sync_fps_divider()`, detects runtime half-rate throttling (`effective_step >= panel_period * 3 / 2` for 2 consecutive frames) and logs `Half-rate pacing: runtime_throttled=...`.
  - When `fps_div > 1 && runtime_throttled`: keeps `should_render()` returning `true` and enables `late_selection` (reusing `fps_div`) so every `VSnc=2` wait slot submits cleanly. Unthrottled `fps_div > 1` still falls back to `should_render()` + `discard_frame`; `fps_div == 1` is unchanged; `late_latch` remains bypassed for `fps_div > 1`.

### 7.3 Build, APK & Live Verification
- **Native builds (0 errors, 0 warnings, `WIVRN_WERROR=ON`):** `cmake --build build-client`, `.cxx/Debug/176o5b2l/arm64-v8a`, `.cxx/RelWithDebInfo/4u1im2a3/arm64-v8a`.
- **Offline APK:** `ANDROID_HOME=/home/yuzu/Android/Sdk JAVA_HOME=/home/yuzu/.jdks/jbr-21.0.11 ./gradlew assembleDebug --offline` → `BUILD SUCCESSFUL in 22s`.
  - Path: `build/outputs/apk/debug/WiVRn-debug.apk`
  - Size: **`63,881,109 B`**, mtime: **`2026-12-19 19:17:10 +0900`**
  - SHA-256: **`6a91c813aff9058657ff2406656654b5f13e5d1eb6e9f90cbac5208a68f666fd`**
- **Quest 3 live check (`pid 25351`, both `debug.wivrn.spacewarp_mv_flip` and `debug.wivrn.spacewarp_debug_force_skip` cleared to empty):**
  - `Half-rate pacing: runtime_throttled=true (step=20823us, panel_period=11111us)`
  - `VrApi : FPS=60/120,Prd=30ms,Tear=0,Early=0,Stale=0,VSnc=2,...,ASW=120,Type=App,E=0.000/0.250,D=0.000/0.000`
  - Zero `DiscardFrame` warnings after `runtime_throttled=true`.
  - *Minor note:* `video_stream_description->refresh_rate` remained `90` after switching panel to `120 Hz` mid-session (`Refresh rate changed from 90 to 120`), so `panel_period` logged `11111us` while `step` was `20823us`; still detected `VSnc=2` accurately. Track `toDisplayRefreshRate` if switching 120→90 or non-throttled modes later.

---

## 8. Stage 2+3 Mock External Depth E2E on Quest 3 & `-O0` Codec Decode Fix (2026-12-19)

### 8.1 Initial Failure (`-O0` in Debug APK)
- Running `tools/mock_external_depth.py --pattern ramp --fps 60 --frames 600` showed WiVRn server cleanly receiving and timing out after 200 ms (`task-276.log:634,645`), and Quest 3 receiving all 40,146 shards (`dup=0, invalid=0, stale=0, failed=0, evicted=0`), **but**:
  - `real=0 marker=13 missing=560 idle=27 | decoded=348 queue_drop=251`, `CPU%` rose `0.47 → 0.80`, and `ASW` fell `120 → 0` (recovering immediately after mock stopped).
- Root cause: `.cxx/Debug/*/arm64-v8a/build.ninja` built `common/spacewarp_codec.cpp` at `-O0` (~28.7 ms/frame decode on Quest 3 ARM64 vs 16.67 ms budget). Discontinuity markers (`marker=13`) bypassed the decode thread and matched `frame_idx` on the exact frame, confirming end-to-end alignment.
- Also noted: `--pattern ramp` produces `89,906 B` (67 shards/frame) due to non-periodic `log2` dither residuals, whereas `--pattern boxes` produces `5,795 B` (5 shards/frame).

### 8.2 Fixes Applied
- `common/CMakeLists.txt`: forced `-O3` on `spacewarp_codec.cpp` (`if (NOT MSVC)`) so Debug APKs decode at full speed (verified `-O3` in `.cxx/Debug/1l3c301h/arm64-v8a/build.ninja`).
- `common/spacewarp_codec.cpp`: optimized `med_zigzag_split_decode()` by hoisting `prev_row`, specializing row 0 / col 0 / interior MED loops, and branching `do_expand` outside the pixel loops (bit-exact output).
- `client/scenes/spacewarp_depth_receiver.{h,cpp}` & `client/scenes/stream.cpp`: added `decode_time_ns` accumulation and `avg_decode_us=` logging in `SpaceWarp depth:`. Staged baseline `client/scenes/stream.{h,cpp}` checksum unchanged (`c71ea2291b829463dd076d1f9ba6923274b7af651c5e9f50311720d97154ab98`).
- `tools/mock_external_depth.py`: vectorized `"boxes"` / `"pulse"` using row templates (`avg_ms=0.089 ms/frame`, `589,824 B`).

### 8.3 Verification Results (APK `63,880,021 B`, `19:28:32`, sha256 `c98b291d…cacebd8`)
- **Unit tests (`-O2 -Werror`):** `test_spacewarp_codec` PASS (`room_384_12b` enc 0.36 / dec 0.34 ms); `test_spacewarp_depth_receiver` PASS (9 groups, 0 warnings).
- **Quest 3 `--pattern boxes --fps 65 --frames 650` (5 shards/frame, 10 s):**
  - `XR_FB_space_warp: allocated real-depth upload slot 384x384 x2 layers` (×2).
  - `19:29:52.229`: `real=468 marker=0 missing=1 idle=131 forced=0 | rx shards=2345 dup=0 invalid=0 stale=0 decoded=469 failed=0 evicted=0 queue_drop=0 avg_decode_us=2914`.
  - `19:30:02.230`: `real=133 marker=12 missing=28 idle=427 forced=0 | rx shards=3017 dup=0 invalid=0 stale=0 decoded=601 failed=0 evicted=0 queue_drop=0 avg_decode_us=2912` (**601/601 real hits, 2.91 ms avg decode**, clean 200 ms timeout fallback to `idle=600`).
  - `VrApi`: `FPS=60/120–61/120, VSnc=2, ASW=117–121, Early=0, Stale=0, App=4.00–4.18ms, GPU%=0.53–0.54, CPU%=0.48–0.53`, 0 `DiscardFrame`.
- **Quest 3 `--pattern ramp --fps 65 --frames 325` (67 shards / ~90 KB/frame stress, 5 s):**
  - `19:30:32.234`: `real=221 marker=0 missing=1 idle=378 forced=0 | rx shards=17891 dup=0 invalid=0 stale=0 decoded=822 failed=0 evicted=0 queue_drop=0 avg_decode_us=3463`.
  - `19:30:42.231`: `real=79 marker=12 missing=28 idle=481 forced=0 | rx shards=23129 dup=0 invalid=0 stale=0 decoded=901 failed=0 evicted=0 queue_drop=0 avg_decode_us=3594` (**300/300 real hits**, `+20,112 shards`, derived `ramp`-only decode ≈ **4.96 ms**, `queue_drop=0`).
  - `VrApi`: `FPS=60/120–61/120, VSnc=2, ASW=116–121, Early=0, Stale=0, App=3.56–4.20ms, GPU%=0.52–0.54, CPU%=0.53–0.59`, 0 `DiscardFrame`.
