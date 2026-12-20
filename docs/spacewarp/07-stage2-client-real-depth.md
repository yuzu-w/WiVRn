# Wave 3B — Stage 2 Client: Real-Depth Receiver, Shader & End-to-End Wiring

- **Status:** `DONE`. All three client targets build with `WIVRN_WERROR=ON` and produce 0 errors and 0 warnings. The unit test passes, including under TSan and ASan/UBSan. On-device testing on Quest 3 is still pending (§7).
- **Date:** 2026-12-19
- **Base:** `main` @ `f3c19410` plus the uncommitted Wave 1/2/3A work. All of it was kept. Nothing was committed and the git index was not touched: the staged `stream.{h,cpp}` diff is byte-identical.
- **Blueprints:**
  - `01-stage1-xr-spacewarp-design.md` §7
  - `02-stage2-server-protocol-design.md` §4.2 and §6.1–6.3
  - `04-stage1-implementation.md` §3
  - `06-stage2-protocol-and-server-wiring.md` §2 and §6
- **Rules followed:** no file under `common/`, `server/` or `tools/` was modified. The unit test only `#include`s `server/driver/spacewarp_sharding.h`, so it can produce shards exactly the way the server does.

---

## 1. Files

### 1.1 Created
| File | Lines | Purpose |
|---|---:|---|
| `client/scenes/spacewarp_depth_receiver.h` | 214 | `wivrn::decoded_depth_frame` and `wivrn::spacewarp_depth_receiver`, the non-blocking receiver for shard reassembly, decoding and the ring buffer |
| `client/scenes/spacewarp_depth_receiver.cpp` | 525 | Shard validation, assembly slots, the decode worker thread, the frame pool, the decoded ring and stats |
| `client/shaders/spacewarp_depth.frag.glsl` | 98 | Real-depth fragment shader. It is compiled to `spacewarp_depth.frag.spv` and used with the existing `spacewarp.vert` |
| `tests/test_spacewarp_depth_receiver.cpp` | 607 | Receiver unit test, built with `-Werror` |
| `docs/spacewarp/07-stage2-client-real-depth.md` | — | This checkpoint |

The shader file is named `*.frag.glsl` instead of `spacewarp_depth.glsl` on purpose. `cmake/CompileGLSL.cmake` compiles a plain `*.glsl` file as **both** a vertex and a fragment stage, and the real-depth path reuses `spacewarp.vert` unchanged. This is the naming used by Stage 1 §7 and `04-stage1-implementation.md` §3.3.

### 1.2 Modified (`client/` only)
| File | Change |
|---|---|
| `client/scenes/stream_spacewarp.h` | Includes the receiver and `vk/allocation.h`. `depth_input::image_view/sampler` (never used by Stage 1) is replaced by `const wivrn::decoded_depth_frame * frame`. Adds `force_const_depth()`, `real_depth_available()`, `select_depth()`, the `depth_upload_slot` double buffer, `depth_ds_layout`, `pipeline_layout_depth`, `pipeline_depth`, `depth_rx_sampler`, `live_force_const_depth_`, `prepare_depth_slot()` and `record_depth_upload()` |
| `client/scenes/stream_spacewarp.cpp` | One `make_pipeline` lambda builds both pipelines. Adds the optional real-depth pipeline (if it fails, the client keeps constant depth only), the live property `spacewarp_force_const_depth`, `select_depth()`, slot preparation and upload, and the effective-mode, `depth_fallback` skip and `pc.mv_scale.w = 0` / `depth_params` rules in `record()` |
| `client/scenes/stream.h` | Adds `operator()(to_headset::spacewarp_data_shard &&)`, `std::unique_ptr<wivrn::spacewarp_depth_receiver> depth_receiver` and `spacewarp_depth_stats` |
| `client/scenes/stream.cpp` | `create()` fills in `info.space_warp` and creates the receiver before the network thread starts. Adds the shard handler. `render()` performs the non-blocking `lookup(frame_idx)`, calls `select_depth()`, passes `sw_input.depth` and logs depth stats every 10 s |

The other files named in the task (`client/wivrn_client.{h,cpp}`, `client/application.cpp` and `client/CMakeLists.txt`) needed **no change**:
- **`headset_info_packet`** is built in `scenes::stream::create()`, not in `application.cpp`.
- **Shard dispatch:** `wivrn_session::poll()` already dispatches every `to_headset::packets` alternative to `scenes::stream::operator()`. The only missing piece was the overload, which is why the client build failed at the end of Wave 3A.
- **CMake:** `client/CMakeLists.txt` uses `CONFIGURE_DEPENDS` globs, which picked up `scenes/*.cpp` and `shaders/*.glsl` automatically. `wivrn-common`, which contains `spacewarp_codec.cpp` and links zlib, was already linked.

---

## 2. Receiver: `spacewarp_depth_receiver`

This follows §6.1 of the design doc. Constants:
- `assembly_slot_count = 4`
- `decoded_ring_size = 8`
- `max_pending_decodes = 2`
- `frame_pool_size = 12`
- `max_frame_age = 3`
- `reset_backward_jump = 1024`

### 2.1 `push_shard(shard_t &&)` on the network thread (no decompression)

The steps run in this order:
1. **Per-shard checks:** reject the shard if `total_shards == 0`, `total_shards > max_shards (256)` or `shard_idx >= total_shards`.
2. **New stream:** if `frame_idx` is more than 1024 below `newest_seen`, treat it as a new stream and reset the assembly state and the ring.
3. **Stale shards:** drop the shard if `frame_idx + 3 < newest_seen`. When `newest_seen` advances, abandon incomplete slots that have fallen out of that window (counted as evicted).
4. **Finished frames:** drop any shard for a frame that already completed or was rejected. A 16-entry ring tracks these frames, so a late UDP duplicate can never re-publish a frame.
5. **Slot lookup:** find the slot for this `frame_idx`, or allocate one: a free slot first, else the oldest slot is evicted. A shard older than every slot is never given a slot by eviction.
6. **Consistency check:** `shard.total_shards` must equal `slot.total_shards`.
7. **Duplicate UDP guard:** `if (slot->shards[shard.shard_idx]) return;` runs **before** the shard is stored and before `++received_count`.
8. **Shard-0 header validation:** this is `classify_header()`. Any failure rejects the whole frame and its remaining shards are dropped.

   | Header case | Rule |
   |---|---|
   | Header missing | Rejected |
   | Discontinuity-only | `uncompressed_size == 0`, `total_shards == 1`, `shard_idx == 0`, the `discontinuity` flag set and an empty payload. The marker is published **immediately** (`valid = false`) and nothing is decoded |
   | `uncompressed_size == 0` without the rest of the discontinuity-only rule | Rejected |
   | Normal frame | `width` and `height` in `[16, 1024]`, `precision_bits` in `[10, 16]`, `uncompressed_size == 4·W·H`, finite `near_z > 0` and `far_z > near_z` for both eyes, a known `depth_format`, and `spacewarp_compression_supported(compression)` |

   Shards other than 0 are never required to carry a header.
9. **Completion:** when `received_count == total_shards`, the shards are moved into a decode job. The queue is bounded to 2: the oldest pending job is dropped, and the network thread never waits.

### 2.2 Decode (worker thread `depth_decoder`)
- The shard payloads are concatenated in `shard_idx` order into a reusable scratch buffer. A single shard (TCP) is decoded in place.
- The call is `spacewarp_decode_depth(..., expand_to_unorm16 = true, frame->pixels)`, which accepts `zlib_med_bs`, `none`, and `lz4_med_bs` when the codec was built with it.
- Output frames come from a pool of 12 `shared_ptr` buffers. A buffer is reused when `use_count() == 1`, so the steady state does no pixel allocations.
- The frame is published in `ring[frame_idx % 8]`. An older frame never overwrites a newer one.

### 2.3 `lookup(frame_idx)` on the render thread
It holds `ring_mutex` for O(1) time and returns `shared_ptr<const decoded_depth_frame>`, or `nullptr` if the frame is not there. It never waits on decoding.

Two more helpers:
- `active(500 ms)`: whether a valid shard arrived recently.
- `get_stats()`: lock-free counters.

`threading::inline_decode` decodes synchronously inside `push_shard`. Only the unit test uses it.

---

## 3. Real-depth MV + depth pass (`stream_spacewarp`)

### 3.1 Vulkan resources
| Resource | Details |
|---|---|
| Sampled depth image | `VK_FORMAT_R16_UINT`, `e2D`, **2 array layers** (layer = eye), usage `eTransferDst \| eSampled`, optimal tiling, view type `e2DArray`. **R16_UINT** is used instead of R16_UNORM because `SAMPLED_IMAGE` is mandatory for R16_UINT, whereas R16_UNORM sampling is optional in Vulkan. The shader uses `texelFetch` and divides by 65535 |
| Staging buffer | `2·W·H·2` bytes, `HOST_ACCESS_SEQUENTIAL_WRITE`, persistently mapped, `memcpy` then `vmaFlushAllocation` |
| Double buffering | `depth_upload_slot[2]` are used alternately. `stream.cpp` already waits on its fence before it records, so the slot being overwritten is never in flight. The double buffer is a second safeguard. A repeated video frame (same decoded object and `frame_idx`) reuses its slot without copying again |
| Sampler | `NEAREST` / `CLAMP_TO_EDGE`. The image is integer-format, and depth is never filtered |
| Descriptor | One `VK_KHR_push_descriptor` set layout, `binding 0 = eCombinedImageSampler` (fragment stage). `VK_KHR_push_descriptor` is already a required device extension (`application.cpp`) |
| Pipelines | `pipeline_const` (Stage 1, layout with no sets) and `pipeline_depth` (`spacewarp.vert` + `spacewarp_depth.frag`, `pipeline_layout_depth`). Both use the same render pass and state, and depth test `ALWAYS` with depth writes enabled |

If R16_UINT cannot be sampled, or the pipeline, sampler or layout cannot be created, a warning is logged and `depth_path_available_ = false`. Stage 1 keeps working with constant depth.

If allocating an upload slot fails at runtime, real depth is disabled permanently and the client falls back to constant depth. SpaceWarp itself is not disabled.

### 3.2 Recording order in `record()`
Nothing is recorded into `cmd` before steps 1–3, so an exception there cannot leave a partial render pass behind.
1. Pick the effective depth source. Real depth needs the pipeline and a complete decoded frame with `pixels.size() == 2·W·H`.
2. `prepare_depth_slot()`, CPU only: lazy (re)allocation when the size changes, then `memcpy` and flush.
3. Resolve **all** per-eye framebuffers. This is the Stage 1 invariant: they are resolved before any render pass begins.
4. `record_depth_upload()`, **outside** any render pass:
   - barrier `UNDEFINED → TRANSFER_DST`, from `FRAGMENT_SHADER` to `TRANSFER`;
   - `vkCmdCopyBufferToImage` with `layerCount = 2` and tight packing (layer stride `W·H` texels, so the buffer is the planar `[Eye0][Eye1]` layout);
   - barrier `TRANSFER_DST → SHADER_READ_ONLY`, from `TRANSFER`/`TRANSFER_WRITE` to `FRAGMENT_SHADER`/`SHADER_READ`.
5. For each eye: `beginRenderPass`, bind `pipeline_depth`, `pushDescriptorSetKHR`, push constants, `draw(3)`, `endRenderPass`.

### 3.3 Push constants (the same 128-byte block as Stage 1)
| Field | Constant depth (`depth_mode = 0`) | Real depth (`depth_mode = 1` log / `2` standard) |
|---|---|---|
| `depth_params` | `(near, far, const_d, log2(far/near))` | **`(out_near, out_far, enc_near, enc_far)`** |
| `mv_scale` | `(sx, sy, sz, const_ndc_z)` | **`(sx, sy, sz, 0.0)`**. With `w = 0`, `spacewarp.vert` never depth-clips the triangle before `gl_FragDepth` is written |
| `view_index` | eye | eye, which is also the array layer of `depth_rx` |
| `flags` bit 0 | frame skip | frame skip: MV = 0, depth is still written |

The two sets of planes:
- **`out_*`:** the planes of the depth swapchain. They are sanitized exactly as in Stage 1: near clamped to `[0.005, 10]`, `far ≥ 2·near`, and far clamped to 100 m or less when the swapchain is `D16_UNORM`. They are also passed as `XrCompositionLayerSpaceWarpInfoFB::nearZ/farZ`, with `minDepth = 0` and `maxDepth = 1`.
- **`enc_*`:** the server's quantization planes, taken from the shard-0 header.

Keeping the two sets separate keeps decoding exact even when the swapchain planes differ, for example the D16 clamp.

### 3.4 Shader math (`spacewarp_depth.frag.glsl`)
```
texel  = clamp(ivec2(inUV * size), 0, size - 1)              // nearest texel, layer = view_index
raw    = texelFetch(depth_rx, (texel, view_index)).r / 65535  // full-range code (codec expanded B bits -> 16)
log  : d = enc_n * exp2(raw * log2(enc_f / enc_n))           // == spacewarp_dequantize_depth(d16_log_depth)
std  : d = enc_n * enc_f / max(enc_f - raw * (enc_f - enc_n), 1e-6)   // == 1 / mix(1/n, 1/f, raw)
d      = clamp(d, out_n, out_f)
z_ndc  = clamp(out_f * (d - out_n) / (d * (out_f - out_n)), 0, 1)     // OpenXR Standard-Z
gl_FragDepth = z_ndc
cur_view  = (mix(tanL, tanR, u) * d, mix(tanU, tanD, v) * d, -d, 1)
prev_clip = prev_clip_from_cur_view * cur_view               // computed in double precision on the CPU (Stage 1)
MV = ((uv*2-1, z_ndc) - prev_clip.xyz / prev_clip.w) * mv_scale.xyz   // cur_ndc - prev_ndc, mv_flip calibration kept
```
This is the Stage 1 constant-depth math with `d` per pixel instead of a constant. The `spacewarp_mv_flip` bitmask applies unchanged. The decode formulas match `spacewarp_dequantize_depth()` in `common/spacewarp_codec.cpp`.

### 3.5 Choosing the depth source per frame: `stream_spacewarp::select_depth(frame, stream_active)`
| Condition | `depth_input` | `FRAME_SKIP_BIT` |
|---|---|---|
| `debug.wivrn.spacewarp_force_const_depth=1`, or no real-depth pipeline | Stage 1 constant depth | Only the usual Stage 1 triggers |
| Decoded frame matching `frame_idx` | Real depth (`d16_log_depth` → mode 1, `d16_unorm_standard` → mode 2), with the header's near and far planes | Set when the server's `discontinuity` flag is on (first frame after a source change), and on the constant-to-real transition (`history.depth_mode` changed) |
| Discontinuity-only marker | Constant depth, `discontinuity = true` | Set |
| No frame, while the depth stream was active within the last 500 ms (lost or late) | Constant depth, `discontinuity = true` | Set |
| No frame, stream inactive | Constant depth | Not set (steady Stage 1) |
| Real depth requested but unusable inside `record()` | Constant depth (`depth_fallback`) | Set |

Video display never waits for depth: `lookup()` either succeeds immediately or the frame falls back.

---

## 4. Client wiring (`stream.{h,cpp}`)
- **`create()`:**
  - If `system.space_warp_supported()` and `hmd_traits.spacewarp_enabled`, it sets `info.space_warp = {min(recommended_w, 1024), min(recommended_h, 1024)}`, using the recommended extent already clamped by `xr::system`.
  - It creates `depth_receiver` **before** `network_thread` starts.
  - It logs `Advertising XR_FB_space_warp to the server: WxH`.
  - The field depends only on the runtime and the startup traits, so the server's reconnect check (`prev_info.space_warp != info.space_warp`) sees the same value each time.
- **`operator()(to_headset::spacewarp_data_shard &&)`:** calls `depth_receiver->push_shard(std::move(shard))`. The whole shard is kept, so `shard.data` keeps owning the buffer `payload` points into. Decoding never happens on the network thread, so video shards are never stalled.
- **`render()`:** inside the SpaceWarp branch, after frame selection:
  1. `lookup(current_blit_handles[0]->feedback.frame_index)`, but only when both eyes have the same `frame_index`;
  2. `active(500 ms)`, then `select_depth()`;
  3. `sw_input.depth = …` is passed to `record()`.

  The `shared_ptr` keeps the frame alive until `record()` returns, which is when the `memcpy` happens.
- **Lifetime:** `~stream()` joins `network_thread` in its body, and `depth_receiver` is a member, destroyed afterwards. Its own destructor stops and joins the `depth_decoder` thread.
- **Diagnostics, every 10 s on the render thread:**
  ```
  SpaceWarp depth: real=… marker=… missing=… idle=… forced=… | rx shards=… dup=… invalid=… stale=… decoded=… failed=… evicted=… queue_drop=…
  ```

---

## 5. Live controls (`adb shell setprop`, polled about once per second)
| Property | Default | Effect |
|---|---|---|
| `debug.wivrn.spacewarp_force_const_depth` | `0` | **New.** `1` forces Stage 1 constant-depth calibration mode even when real depth arrives (A/B test). On Linux the equivalent is the `WIVRN_SPACEWARP_FORCE_CONST_DEPTH` environment variable, read at startup |
| `debug.wivrn.spacewarp_enabled` | `true` | Stage 1: turns SpaceWarp submission on or off live |
| `debug.wivrn.spacewarp_mv_flip` | `0` | Stage 1 calibration bitmask. Also applies to real depth |
| `debug.wivrn.spacewarp_const_depth_m` | `2.0` | Distance of the constant-depth plane, used in fallback and forced mode |
| `debug.wivrn.spacewarp_near_z` / `spacewarp_far_z` | `0.05` / `1000` | Swapchain planes in constant mode |
| `debug.wivrn.spacewarp_debug_force_skip` | `false` | Sets `FRAME_SKIP_BIT` on every frame |

Server side (unchanged, from Wave 2/3A):
- `WIVRN_FORCE_DEPTH_CAPTURE=1`
- `WIVRN_SPACEWARP_MAX_DEPTH_DIM` (default 384)
- external depth through `tools/mock_external_depth.py`

---

## 6. Build and test results

### 6.1 Client builds (`WIVRN_WERROR:BOOL=ON` confirmed in each `CMakeCache.txt`)
| Target | Command | Result |
|---|---|---|
| Linux client | `cmake --build build-client` | **PASS**: exit 0, **0 warnings, 0 errors**. Compiled `spacewarp_depth.frag.spv`, `wivrn_shaders.cpp`, `spacewarp_depth_receiver.cpp`, `stream_spacewarp.cpp`, `stream_network.cpp` and `stream.cpp`, and linked `bin/wivrn` |
| Android arm64-v8a Debug | `/home/yuzu/Android/Sdk/cmake/3.31.5/bin/ninja -C .cxx/Debug/176o5b2l/arm64-v8a` | **PASS**: exit 0, **0 warnings, 0 errors**, `libwivrn.so` linked |
| Android arm64-v8a RelWithDebInfo | `/home/yuzu/Android/Sdk/cmake/3.31.5/bin/ninja -C .cxx/RelWithDebInfo/4u1im2a3/arm64-v8a` | **PASS**: exit 0, **0 warnings, 0 errors**, `libwivrn.so` linked |

This also fixes the expected Wave 3A client failure: `std::visit` had no `operator()(spacewarp_data_shard &&)`.

### 6.2 Unit test
```bash
g++ -std=c++23 -O2 -Wall -Wextra -Wpedantic -Wundef -Werror \
  -Wno-missing-field-initializers -Wno-unused-parameter -Wno-sign-compare \
  -Icommon -Iclient/scenes -Iserver/driver -isystem external \
  tests/test_spacewarp_depth_receiver.cpp client/scenes/spacewarp_depth_receiver.cpp \
  common/spacewarp_codec.cpp common/smp.cpp common/crypto.cpp \
  -lz -lcrypto -lspdlog -lfmt -pthread -o /tmp/test_spacewarp_depth_receiver
/tmp/test_spacewarp_depth_receiver
```
Output (exit 0):
```
[PASS] multi-shard in-order reassembly + zlib_med_bs decode (12 shards, 15549 B)
[PASS] out-of-order shards (shuffled, header last-ish) and interleaved frames
[PASS] duplicate UDP shard guard (before counting, and after completion)
[PASS] discontinuity-only shard marker, flagged full frame, flagless empty frame rejected
[warning] SpaceWarp depth: failed to decode frame 1002 (64x64, 8302 B compressed)   <- expected (corrupt payload case)
[PASS] corrupt shard-0 header rejection (12 cases), missing header, corrupt payload, per-shard consistency
       lz4_med_bs not compiled in: rejection checked in corrupt-header test
[PASS] spacewarp_codec round-trip through the receiver (none multi-shard, zlib TCP single shard)
[PASS] decoded ring eviction (size 8) and pooled frame lifetime
[info] SpaceWarp depth: frame index jumped back from 5000 to 1, resetting receiver   <- expected
[PASS] stale frame drop, assembly slot eviction, frame index reset
[PASS] worker thread decode, concurrent lookup (348 hits), bounded queue (dropped 0)
ALL spacewarp_depth_receiver tests PASSED
```
Every shard in the test goes through real `serialization_packet` → `deserialization_packet`, so `payload` points into `data_holder`, the same as on the network thread. The shards themselves are generated by the server's `spacewarp_emit_shards()`.

What the test covers:
- **Reassembly:**
  - in-order and shuffled shards, with the header not first;
  - two interleaved frames;
  - duplicates, both before completion (`received_count` cannot reach the total) and after it (no re-publish).
- **Headers:**
  - discontinuity-only markers;
  - a full frame carrying the discontinuity flag;
  - a flagless empty frame, which is rejected;
  - 12 corrupt shard-0 headers: `precision_bits` 9 and 17, near 0, negative or NaN, far infinite or ≤ near, size mismatch, width < 16, height > 1024, bad `depth_format`, bad compression;
  - a missing header;
  - a corrupt payload (decode failure).
- **Per-shard consistency:** `total_shards` 0, `idx ≥ total`, `total > 256`, and a slot mismatch.
- **Codec:** `none` multi-shard, and a single zlib shard (TCP).
- **Memory and eviction:**
  - ring eviction;
  - a held frame surviving eviction;
  - the stale window;
  - slot eviction;
  - a backward `frame_idx` jump.
- **Threading:** the worker thread, a concurrent `lookup()` from another thread, and the bounded queue.

The same build with `-fsanitize=thread`, and with `-fsanitize=address,undefined`, exits 0 with no sanitizer reports.

### 6.3 Not run
- `./gradlew assembleDebug` (APK packaging) and anything on the device.
- Server and dashboard rebuilds: nothing under `common/` or `server/` changed since Wave 3A.

---

## 7. Quest 3 end-to-end checklist
Server, dashboard and APK must all be built from this tree (`protocol_version 0xb04c9192c73e9108`).

1. **Build and install:**
   ```bash
   ./gradlew assembleDebug --offline
   adb install -r build/outputs/apk/debug/WiVRn-debug.apk
   ```
   Rebuild `build-server` too.
2. **Logcat:**
   ```bash
   adb logcat -c
   adb logcat -s WiVRn:I | grep -iE "space_warp|spacewarp|SpaceWarp depth"
   ```
   - Startup: `SpaceWarp (XR_FB_space_warp) support: true (recommended WxH)`, then `Advertising XR_FB_space_warp to the server: WxH`.
   - Stream start with `fps_divider = 2`: `Initialized XR_FB_space_warp…` and `XR_FB_space_warp real-depth pipeline ready (R16_UINT 2-layer, force_const_depth=false)`.
3. **Server, native depth:** run an OpenXR app that submits `XR_KHR_composition_layer_depth` with `fps_divider = 2`.
   - After about 10 s the client logs `SpaceWarp depth: real=N …` with `real` close to the rendered frame count, and `missing` and `invalid` near 0.
   - `allocated real-depth upload slot WxH x2 layers` appears twice, once per slot, at startup and after each size change.
4. **Server, mock external depth (Stage 3 path, no game needed):**
   ```bash
   WIVRN_FORCE_DEPTH_CAPTURE=1 wivrn-server …
   python3 tools/mock_external_depth.py
   ```
   Expect `real` > 0 and `rx … decoded` increasing. Stopping the mock should produce a few `marker`/`missing` frames (`FRAME_SKIP`), then `idle` once nothing has arrived for 500 ms.
5. **A/B test against Stage 1:**
   ```bash
   adb shell setprop debug.wivrn.spacewarp_force_const_depth 1
   ```
   - The log shows `force_const_depth=true` and the stats count `forced`.
   - Near and far objects warp as a single plane at `spacewarp_const_depth_m`.
   - Switch back with `0`: near/far parallax during strafing should look clearly more stable with real depth.
6. **Check that motion vectors are consumed:** `spacewarp_mv_flip 32` (zero MV) should bring back ATW judder, and `spacewarp_debug_force_skip true` should bring back 45 Hz judder.
7. **Loss and lateness:**
   - Under Wi-Fi stress, or with a large network delay, video must never stall. `missing` rises, and those frames are skipped instead of being warped wrongly.
   - No `XR_FB_space_warp frame render failed` and no `real-depth upload failed`.
8. **Lifecycle:** run through all of these with no crash, no stuck swapchain and no black frame. The first frame after each one is skipped:
   - opening and closing the in-stream GUI;
   - recentering;
   - toggling `fps_divider` 2 → 1 → 2 live;
   - pausing and resuming for more than 3 s;
   - reconnecting.
9. **Validation layers:** run `./gradlew assembleDebugWithValidationLayer --offline` once with real depth active. There should be no `VUID-*` errors, in particular for:
   - push descriptor layouts;
   - `R16_UINT` + `usampler2DArray` with a `NEAREST` sampler;
   - the copy barriers;
   - the `gl_FragDepth` pipeline.
10. **Reset:** set `spacewarp_force_const_depth` back to `0`, and the Stage 1 properties back to their defaults (`04-stage1-implementation.md` §5.2 step 7).

## 8. Notes and follow-ups
- `PROGRESS.md` and `99-verification-log.md` belong to `verifier` and were not edited. The Wave 3 row should become `3A DONE / 3B DONE (pending verifier + Quest 3)`.
- **Depth image orientation:** row 0 of the image is assumed to be the top of the eye (`angleUp`), matching `inUV.y = 0` and the server's `depth_downsample.comp` mapping over `dvd.sub.rect` with its `flip_y` handling. If on-device testing shows vertically mirrored depth (depth/MV misaligned only on vertical motion near silhouettes), the fix belongs on the server side so that client and server conventions stay single-sourced.
- **Possible improvement:** with `fps_divider > 1`, a frame could wait briefly for late depth, but that would break the "never block video" rule. The current behaviour is to skip.
