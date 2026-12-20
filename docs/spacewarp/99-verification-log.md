# WiVRn SpaceWarp — Independent Verification Log

> Maintained by `verifier`. Every code change and design blueprint is audited read-only against the actual repository sources, headers, and build system before sign-off.

---

## 2026-12-19 — Phase 1 Environment & Toolchain Audit

- **Scope:** Host toolchain, `build-client`, `build-server`, Android SDK/NDK/Gradle, shader compilation (`cmake/CompileGLSL.cmake`), unit test setup, OpenXR/Vulkan headers, and compression libraries (`zlib`, `lz4`, `zstd`).
- **Status:** `PASS` — documented in [ENV-and-build-guide.md](ENV-and-build-guide.md) and indexed in [PROGRESS.md](PROGRESS.md).
- **Key Findings Flagged for Subsequent Reviews:**
  1. `WIVRN_WERROR=ON` is enabled on Linux client, Linux server, and Android builds.
  2. Android uses Vulkan headers `1.3.268.0` and OpenXR headers `1.1.59` (both `XR_FB_space_warp` v2 and `XR_EXT_frame_synthesis` v1 are present).
  3. `server/CMakeLists.txt` line 55 currently disables `XRT_FEATURE_OPENXR_LAYER_DEPTH` (`OFF`) — Stage 2 design must address enabling it.
  4. Compression libraries: `zlib` is built into both host Linux and Android NDK 29 sysroot (`libz.so`/`libz.a`), whereas `lz4` and `zstd` are host-only and **not** present in Android NDK 29 or `.cxx/_deps`.
  5. Pre-existing `.cxx/RelWithDebInfo/4u1im2a3/arm64-v8a` and `.cxx/Debug/176o5b2l/arm64-v8a` allow fast offline native `arm64-v8a` compilation verification via Android SDK Ninja even inside the sandbox.

---

## 2026-12-19 — Stage 0 Code & Report Audit (`stage0-dev`, board #7)

- **Scope:** Working-tree diff in [stream.cpp](file:///home/yuzu/Android/WiVRn/client/scenes/stream.cpp) and [stream.h](file:///home/yuzu/Android/WiVRn/client/scenes/stream.h), staged baseline preservation (`git diff --cached`), and checkpoint report [00-stage0-half-fps.md](file:///home/yuzu/Android/WiVRn/docs/spacewarp/00-stage0-half-fps.md).
- **Status:** `PASS` (code, edge cases, and Linux/Android native builds verified; on-device Quest 3 test pending host APK packaging & headset run).
- **Checklist Findings:**
  1. **Baseline preservation:** `git status -s` shows `MM client/scenes/stream.cpp` and `MM client/scenes/stream.h` only; pre-existing staged diff (`git diff --cached`) is 100% preserved untouched.
  2. **`fps_divider == 1` zero-regression:** `active_fps_divider` defaults to `1`; `sync_fps_divider()` is a no-op with zero log output on startup and every frame. `on_focused()` reset is a no-op on initial entry and strictly safer after `>3s` unfocused suspend.
  3. **Swapchain acquire/release & Quest 3 flicker (`3076f871`):** When `fps_divider > 1`, `late_selection` evaluates to `false`. On repeated frames (`times_displayed >= 2`, `discard_frame == true`, non-interactable GUI), `render_frame == false` skips the entire `if (render_frame)` block (0 acquires, 0 waits, 0 releases, 0 `xrEndFrame`). On rendered frames (`render_frame == true`), acquire/wait/submit/release are strictly 1:1 balanced.
  4. **PICO (`discard_frame == false`) safety:** `should_render()` short-circuits to `true` on `not discard_frame`, so every `xrBeginFrame` is paired with `xrEndFrame`.
  5. **`late_latch` bypass & state safety:** Bypassed in all three entry points (`before_wait_frame`, `late_latch_begin_frame`, `late_latch_end_frame`), `submit_time` guarded by `if (late_latch.timing)`, and `reset_late_latch()` clears `late_latch = {}` + `compact_late_latch_sleep = 0` on divider transitions (`1 <-> 2`) and `on_focused()`. Prevents both `extra_safety` panic ramp-up and silent `extra_safety` erosion down to `0us`.
  6. **Vulkan resource & timestamp safety:** Moving `query_pool_filled = true` after `queue.lock()->submit()` inside `if (render_frame)` ensures skipped frames never read unsubmitted queries. Unsubmitted `command_buffer` stays in Recording state and is validly reset on next frame; `*fence` stays signaled.
  7. **Thread safety & live GUI toggle:** All readers/writers of `config.fps_divider`, `active_fps_divider`, and `late_latch` run sequentially on `application_thread` (`client/application.cpp:1818-1866`). Live mid-stream toggling (`1 -> 2` and `2 -> 1`, including Refresh Rate -> `Auto`) transitions cleanly inside `late_latch_end_frame()` without recording corrupted transition frames.
  8. **Cropped FOV & GUI overlay:** `foveation_center.take_packet()` returns `std::nullopt` on skipped renders; interactable GUI tabs keep rendering at full refresh rate while non-interactable tabs discard repeated frames and keep `read_actions()` / `plots_toggle` active every vsync.
  9. **Independent build verification (all `WIVRN_WERROR=ON`, exit 0, zero warnings):**
     - `cmake --build build-client` — PASS (`stream.cpp.o` verified newer than source and exports `sync_fps_divider` / `reset_late_latch`).
     - `/home/yuzu/Android/Sdk/cmake/3.31.5/bin/ninja -C .cxx/Debug/176o5b2l/arm64-v8a` — PASS (`stream.cpp.o` verified with `llvm-nm`).
     - `/home/yuzu/Android/Sdk/cmake/3.31.5/bin/ninja -C .cxx/RelWithDebInfo/4u1im2a3/arm64-v8a` — PASS.
- **Minor non-blocking observation:** If a user hand-edits `client.json` to have `preferred_refresh_rate = 0` (Auto) alongside `fps_divider = 2` (impossible via the UI, which resets `fps_divider = 1` on Auto), the server would run full-rate while the client thinks `fps_divider > 1`. Low risk; no change required for Stage 0.

---

## 2026-12-19 — Stage 2 & Stage 3 Blueprints Audit (`server-proto-arch`, board #9, #12)

- **Scope:** [02-stage2-server-protocol-design.md](02-stage2-server-protocol-design.md) and [03-stage3-dxvk-ipc-design.md](03-stage3-dxvk-ipc-design.md).
- **Status:** `PASS` (after 1 review round in #10; all 5 items cleanly resolved in #12).
- **Verified Facts & Checks:**
  1. **Protocol versioning & zero-copy serialization:** Cross-checked `common/protocol_version.h:8-9`, `common/wivrn_serialization.h:549-611, 919-976, 1007-1017`, `common/wivrn_sockets.cpp:287-304`, and `tools/wireshark/dissector.cpp:748`. `spacewarp_data_shard` aggregate layout with trailing `data_holder` and `max_payload_size = 1360` yields `1412 B` worst-case UDP datagram (below 1452/1472 B MTU and 2048 B `recvmmsg` buffer).
  2. **Compression library matrix alignment:** Matches `ENV-and-build-guide.md` §5 (`zlib` in Linux & Android NDK 29; `lz4`/`zstd` absent on Android). Vendoring 2-file BSD-2-Clause `lz4.{h,c}` under `external/lz4/` (without `-Werror`) plus optional `ZLIB::ZLIB` enum support keeps builds 100% offline-safe and satisfies `WIVRN_WERROR=ON`. MED 2D + ZigZag bijection verified for all 16-bit differences.
  3. **Server depth pipeline & Monado plumbing:** Confirmed `server/CMakeLists.txt:55` (`XRT_FEATURE_OPENXR_LAYER_DEPTH OFF` → must flip to `ON`), `server/compositor/compositor.cpp:305, 327-532, 634, 734-738` (`comp_vulkan_formats_copy_to_info` automatically populates depth formats; `images[i].frame_index = frame.rendering.id`), and `server/compositor/layer_squasher.cpp:682-693`. Dual-semaphore async design (`compute_sem` awaited before GC, `copy_sem` awaited on `depth_sender_thread`) adds zero delay to video encoders.
  4. **Stage 3 IPC & DXVK design:** Aligned with `server/driver/external_gaze.{h,cpp}`, `server/driver/configuration.h:69-74`, `server/driver/wivrn_session.cpp:368-382, 1231-1293`, and `server/utils/wivrn_vk_bundle.cpp:234-254`. Verified all 64-byte SHM struct layouts/offsets (`WVD1`) and all DXVK Reversed-Z / Standard-Z finite & infinite projection-matrix extraction formulas.
- **Issues Caught in #10 & Verified Fixed in #12:**
  1. `depth_downsample.comp` dispatch mismatch (`div_up(dst_w, 8)` vs `div_up(dst_w / 2, 8)` 2× OOB risk) → unified on `(div_up(dst_w / 2, 8), div_up(dst_h, 8), 2)` with bounds guard `ix_odd >= dst_w || iy >= dst_h`.
  2. `push_shard` duplicate UDP packet counting bug → guarded with `if (slot.shards[shard.shard_idx]) return;`, `total_shards` consistency check, and full shard-0 header validation (`precision_bits`, finite `near_z < far_z`, `uncompressed_size == 4 * w * h`).
  3. Missing NaN/`<= 0` clip-plane rejection and `comp_frame_clear_locked` (`compositor.cpp:501`) ordering note → both added explicitly.
  4. Lock-free seqlock reader memory-ordering bug (`memcpy` potentially sinking past `s2` load) + fallback slot re-check + dual-atomic `latest_slot`/`latest_frame_seq` skew → fixed with `s = latest_seq % kNumSlots`, writer `acq_rel` fence after odd `state_seq`, fallback `s1` re-load & `hdr.frame_seq > last_consumed_seq` check, and explicit `std::atomic_thread_fence(std::memory_order_acquire)` between copy and `s2` load.
  5. Standard-Z infinite-far projection extraction branch → added explicitly alongside Reversed-Z.

---

## 2026-12-19 — Stage 1 `XR_FB_space_warp` Blueprint Audit (`xr-spacewarp-arch`, board #11, #16)

- **Scope:** [01-stage1-xr-spacewarp-design.md](01-stage1-xr-spacewarp-design.md).
- **Status:** `PASS` (after 1 review round in #14; all 5 items cleanly resolved in #16).
- **Verified Facts & Checks:**
  1. **OpenXR headers & tokens:** Cross-checked `.cxx/RelWithDebInfo/4u1im2a3/arm64-v8a/_deps/openxr_loader-src/include/openxr/openxr.h` (`1.1.59`, lines 596–597, 622–623, 6018–6047) and `/usr/include/openxr/openxr.h` (`1.1.60`). Confirmed `XR_FB_space_warp` v2, `XR_EXT_frame_synthesis` v1, absence of `supportsSpaceWarp` bool, and OpenXR 1.1 `version_info` compatibility (`client/xr/instance.cpp:65-95`).
  2. **Swapchains & `scene::render_end()` `next`-chain:** Verified `client/xr/swapchain.cpp:46-59` already assigns `SAMPLED_BIT | COLOR_ATTACHMENT_BIT` (RGBA16F) and `SAMPLED_BIT | DEPTH_STENCIL_ATTACHMENT_BIT` (depth) with zero changes needed; `client/scene.cpp:414-448` prepend pattern safely chains both `depth_views` and `space_warp_views` onto `color.next` without clobbering or dangling pointers; `set_space_warp()` executes before `draw_gui()`.
  3. **Client utilities & extensions:** Confirmed `client/utils/glm_cast.h:29-32` quaternion field-order bug (`XrQuaternionf(q.w, q.x, q.y, q.z)` — blueprint correctly forbids using it), confirmed `env<float>` is currently missing in `client/utils/env.h`, confirmed `VK_KHR_push_descriptor` is unconditionally enabled at `client/application.cpp:896`, and confirmed `client/scenes/stream.cpp:1849-1865` (`on_xr_event`) handles `XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING`.
  4. **3D Camera Motion Vector math & sign conventions:** Independently verified all matrix entries of column-major Vulkan Standard-Z $P(\text{fov}, z_n, z_f)$, double-precision relative eye transform $T_{\text{prev\_view}\leftarrow\text{cur\_view}}$, `appSpaceDeltaPose` composition, direct view-space unprojection, canonical `cur_ndc - prev_ndc` formula against Meta AppSW / Vulkan specs, and all 5 worked numerical examples in §4.5 (stationary, +X strafe, +Y bob, -Z lean, +5° yaw). Live-reloadable `spacewarp_mv_flip` bitmask cleanly covers Vulkan Y-down vs OpenGL Y-up (`| 2`), `prev - cur` (`7`), XY half-scale (`| 8`), Z 2× scale (`| 16`), and zero-MV (`32`).
  5. **Vulkan RenderPass & lifecycle:** Verified `depthTestEnable = VK_TRUE` + `eAlways`, `eDepth | eStencil` aspectMask for packed depth-stencil formats, `(mv_idx, depth_idx, view)` framebuffer pairing cache, member destruction order, and 11-trigger `FRAME_SKIP_BIT` state machine aligned with post-Stage-0 `stream.cpp`.
- **Issues Caught in #14 & Verified Fixed in #16:**
  1. Nonexistent Gradle task `assembleStandardRelWithDebInfo` (§8.1) → replaced with verified `build.gradle:177-222` tasks (`assembleDebug`, `assembleRelease`, `assembleReleaseDebuggable`, `assembleDebugWithValidationLayer`).
  2. Live-reload latch deadlock for `debug.wivrn.spacewarp_enabled` `1 → 0 → 1` → `poll_live_properties()` made public and called unconditionally per rendered frame before evaluating `submit_spacewarp`.
  3. Partial-failure swapchain leak in `acquire()` / exception safety → replaced with move-only RAII `stream_spacewarp::acquired_frame` with per-swapchain rollback on throw.
  4. Missing `maxSwapchainImageWidth/Height` clamp in `xr::system` (§2.2) → added clamp against `prop.graphicsProperties` before caching.
  5. Null guard on `current_blit_handles[0..1]` in Trigger #8 and explicit `pc.mv_scale.w = 0.0f` contract for Stage 2 shared `spacewarp.vert` → both added explicitly.

---

## 2026-12-19 — Stage 1 Client Implementation Audit (`xr-spacewarp-arch`, board #19, #21)

- **Scope:** New files [spacewarp.glsl](file:///home/yuzu/Android/WiVRn/client/shaders/spacewarp.glsl), [stream_spacewarp.h](file:///home/yuzu/Android/WiVRn/client/scenes/stream_spacewarp.h), [stream_spacewarp.cpp](file:///home/yuzu/Android/WiVRn/client/scenes/stream_spacewarp.cpp), [04-stage1-implementation.md](04-stage1-implementation.md); modified files `client/application.cpp`, `client/xr/system.{h,cpp}`, `client/scene.{h,cpp}`, `client/utils/env.h`, `client/hmd_traits.h`, `client/scenes/stream.{h,cpp}`.
- **Status:** `PASS` (after 1 review round in #20; all 3 items fixed and rebuilt cleanly in #21).
- **Verified Checks:**
  1. **Strict boundary & baseline preservation:** Zero edits to `common/*`, `server/*`, `tools/*`, `client/xr/swapchain.*`, or `client/CMakeLists.txt`. Pre-existing staged diff (`git diff --cached`) and Stage 0 working-tree edits preserved completely intact.
  2. **OpenXR extension & safe `next`-chain:** `XR_FB_SPACE_WARP_EXTENSION_NAME` requested as optional extension; `XrSystemSpaceWarpPropertiesFB` queried under `has_extension` guard and clamped to `graphicsProperties.maxSwapchainImageWidth/Height`; `scene::render_end()` resets `color.next = nullptr` and prepends both `depth_views` and `space_warp_views` cleanly; `set_space_warp()` runs before `draw_gui()`.
  3. **Vulkan RenderPass, swapchains & RAII safety:** Negotiates `eR16G16B16A16Sfloat` + prioritized depth format against both `xrEnumerateSwapchainFormats` and `optimalTilingFeatures` (clamping `farZ <= 100 m` for `D16_UNORM`); uses packed depth-stencil `eDepth | eStencil` aspectMask; fixed-function depth write (`depthTestEnable = VK_TRUE`, `depthCompareOp = eAlways`, `gl_Position.z = pc.mv_scale.w`, with `0.0f` for Stage 2 `depth_mode != constant_meters`); move-only RAII `acquired_frame` with reverse-order release and partial-acquire rollback; strict member destruction order + `device.waitIdle()` in `~stream_spacewarp()`.
  4. **MV math, live calibration & `FRAME_SKIP_BIT`:** Double-precision relative eye transforms with explicit `(w, x, y, z)` quaternion construction (avoiding `glm_cast` quat bug); canonical `cur_ndc - prev_ndc` + `spacewarp_mv_flip` bitmask; unconditional `poll_live_properties()` per rendered frame before `submit_spacewarp`; all 11 discontinuity triggers implemented; `fps_divider == 1` and non-AppSW runtimes have zero swapchain allocations and zero regression.
  5. **Issues caught in #20 & verified fixed in #21:**
     - Pre-resolved both `fbs[0..1]` before beginning any render pass in `record()` (eliminating partial-record use-after-release if `view = 1` lazy framebuffer allocation threw).
     - Zero-initialized `std::array<XrPosef, view_count> pose{};` in `stream.cpp:1114` (avoiding copying indeterminate floats on null eye handles).
     - Corrected APK path (`build/outputs/apk/debug/WiVRn-debug.apk`) and UI menu name (`Settings → Video`) in `04-stage1-implementation.md`.
  6. **Independent build verification (all `WIVRN_WERROR=ON`, exit 0, 0 warnings; freshly compiled `stream_spacewarp.cpp.o` & `spacewarp.{vert,frag}.spv` confirmed):**
     - `cmake --build build-client` — PASS (`build-client/bin/wivrn`)
     - `/home/yuzu/Android/Sdk/cmake/3.31.5/bin/ninja -C .cxx/Debug/176o5b2l/arm64-v8a` — PASS (`libwivrn.so`)
     - `/home/yuzu/Android/Sdk/cmake/3.31.5/bin/ninja -C .cxx/RelWithDebInfo/4u1im2a3/arm64-v8a` — PASS (`libwivrn.so`)

---

## 2026-12-19 — Wave 2 Server Depth Capture, `spacewarp_codec` & Stage 3 External Depth IPC Audit (`server-proto-arch`, board #22, #25)

- **Scope:** New files [spacewarp_codec.h](file:///home/yuzu/Android/WiVRn/common/spacewarp_codec.h), [spacewarp_codec.cpp](file:///home/yuzu/Android/WiVRn/common/spacewarp_codec.cpp), [depth_downsample.comp](file:///home/yuzu/Android/WiVRn/server/compositor/shaders/depth_downsample.comp), [depth_capture.h](file:///home/yuzu/Android/WiVRn/server/compositor/depth_capture.h), [depth_capture.cpp](file:///home/yuzu/Android/WiVRn/server/compositor/depth_capture.cpp), [external_depth.h](file:///home/yuzu/Android/WiVRn/server/driver/external_depth.h), [external_depth.cpp](file:///home/yuzu/Android/WiVRn/server/driver/external_depth.cpp), [mock_external_depth.py](file:///home/yuzu/Android/WiVRn/tools/mock_external_depth.py), [test_spacewarp_codec.cpp](file:///home/yuzu/Android/WiVRn/tests/test_spacewarp_codec.cpp), [test_external_depth.cpp](file:///home/yuzu/Android/WiVRn/tests/test_external_depth.cpp), [05-stage2-server-and-stage3-ipc-impl.md](05-stage2-server-and-stage3-ipc-impl.md); modified files `common/CMakeLists.txt`, `server/CMakeLists.txt`, `server/compositor/compositor.{h,cpp}`, `server/driver/configuration.{h,cpp}`.
- **Status:** `PASS` (after 1 review round in #24; all 4 items fixed, rebuilt, and re-tested cleanly in #25).
- **Verified Checks:**
  1. **Strict Wave 2 boundary compliance:** Zero edits to `common/wivrn_packets.h`, `server/driver/wivrn_session.*`, or `client/*`. Monado `XRT_FEATURE_OPENXR_LAYER_DEPTH=ON` confirmed in `build-server/CMakeCache.txt` and `xrt_config_build.h`.
  2. **Codec & cross-platform compression (`common/spacewarp_codec.{h,cpp}`):** `ZLIB::ZLIB` links cleanly on both Linux host and Android NDK 29 (Debug & RelWithDebInfo `arm64-v8a`), with optional auto-detected `external/lz4` support. Verified clip normalization (Standard/Reversed-Z, finite/infinite farZ, NaN/degenerate rejection), 2D MED + zigzag + byte-plane split + raw deflate (`-MAX_WBITS`, `Z_BEST_SPEED`), and bit-exact `[10..16]`-bit quantization & `spacewarp_expand_to_unorm16` expansion.
  3. **Server depth capture & compositor integration (`depth_capture.{h,cpp}`, `depth_downsample.comp`, `compositor.{h,cpp}`):** Confirmed video-first ordering (submitted AFTER color squasher+foveation `submit2` and `encoder->present_image()` + `encode_request.notify_all()`), safe Monado depth swapchain lifetime (submitted BEFORE `comp_frame_clear_locked` with dual-semaphore wait `{*sem, depth_compute_sem}` while pinning local `shared_ptr<depth_capture>`), Priority 1 (`XRT_LAYER_PROJECTION_DEPTH` with pose/FOV alignment check on multi-layer squash) > Priority 2 (`external_depth_receiver`) > Priority 3 (discontinuity fallback), and async DMA readback + compression on `sender_thread`.
  4. **Stage 3 IPC sidecar & mock producer (`external_depth.{h,cpp}`, `configuration.{h,cpp}`, `mock_external_depth.py`):** Verified `WVD1` 4-slot lock-free SHM layout (`static_assert` 64-byte headers, `0600` + `O_NOFOLLOW` + `uid` + `flock` security checks, `WVDP` 24-byte loopback-only UDP notify), deterministic `latest_seq % 4` slot selection + `(s+3)%4` fallback, and byte-exact ABI parity with `tools/mock_external_depth.py`.
  5. **Issues caught in #24 & verified fixed in #25:**
     - Added closing seqlock validation (`std::atomic_thread_fence(std::memory_order_acquire)` + `s1 == s2`) inside `if (not fresh)` in `external_depth.cpp:298-306` before advancing `last_consumed_seq` (eliminating torn-read sequence poisoning).
     - Added `reject_frame()` timeout enforcement across all rejection paths in `external_depth.cpp:206-216, 263, 305-347` (eliminating infinite discontinuity emission when an active producer writes a corrupt header or crashes mid-write leaving `state_seq` odd) + regression tests in `tests/test_external_depth.cpp:251-283`.
     - Encoded per-eye `flip_y` (`input.flip_y ^ (orig_h < 0)`) and `flip_x` (`orig_w < 0`) in `depth_capture.cpp:379-398, 422-438` and `depth_downsample.comp:40-70` for exact orientation parity with `foveation.cpp:509-538`.
     - Deferred `sem_seq = seq` commit in `depth_capture.cpp:507, 545` until after `vk.queue.queue.submit2(...)` succeeds (preventing 1s destructor hang on submit failure).
     - Aligned `05-stage2-server-and-stage3-ipc-impl.md:126-127, 230` to verified `02-stage2-server-protocol-design.md` §3.2–3.3 (`std::optional<space_warp_description> space_warp`; discontinuity-only shard `total_shards = 1, shard_idx = 0, uncompressed_size = 0, payload = {}`).
  6. **Independent builds & test execution (all `WIVRN_WERROR=ON`, exit 0, 0 warnings):**
     - `cmake --build build-server` — PASS (`wivrn-server`, `depth_downsample.spv` = 15,237 B, `depth_capture.cpp.o`, `external_depth.cpp.o`, `spacewarp_codec.cpp.o`)
     - `cmake --build build-client` — PASS (`wivrn`, `spacewarp_codec.cpp.o`)
     - `/home/yuzu/Android/Sdk/cmake/3.31.5/bin/ninja -C .cxx/Debug/176o5b2l/arm64-v8a` — PASS (`libwivrn.so`, `spacewarp_codec.cpp.o`)
     - `/home/yuzu/Android/Sdk/cmake/3.31.5/bin/ninja -C .cxx/RelWithDebInfo/4u1im2a3/arm64-v8a` — PASS (`libwivrn.so`, `spacewarp_codec.cpp.o`)
     - `tests/test_spacewarp_codec.cpp` (`-Wall -Wextra -Wpedantic -Wundef -Werror`) — ALL PASS (`room_384_12b` 50.04×, 4.24 Mbps @45fps, 0.37 ms enc / 0.38 ms dec; `vr_crowd_384_12b` 11.82×, 17.96 Mbps @45fps, 0.65 ms enc / 0.56 ms dec)
     - `tests/test_external_depth.cpp` (`-Wall -Wextra -Wpedantic -Werror`, incl. live `tools/mock_external_depth.py` integration, rejection-path timeouts, and 250/2275 concurrent tear-free seqlock stress) — ALL PASS
     - `python3 -m py_compile tools/mock_external_depth.py && python3 tools/mock_external_depth.py --help` — PASS

---

*(Wave 2 complete! Ready for Wave 3: end-to-end protocol wiring in `common/wivrn_packets.h`, `server/driver/wivrn_session.*`, and client real-depth shader/receiver.)*

---

## 2026-12-19 — Wave 3 (3A protocol + server wiring, 3B client real depth) Final Audit, Cross-Build, APK & Tests (`verifier`, Wave 3C)

- **Scope:**
  - Wave 3A: `common/wivrn_packets.h`, `server/driver/spacewarp_sharding.h`, `server/driver/wivrn_session.{h,cpp}`, `server/compositor/compositor.{h,cpp}`, `tests/test_spacewarp_sharding.cpp` ([06-stage2-protocol-and-server-wiring.md](06-stage2-protocol-and-server-wiring.md)).
  - Wave 3B: `client/scenes/spacewarp_depth_receiver.{h,cpp}`, `client/scenes/stream_spacewarp.{h,cpp}`, `client/scenes/stream.{h,cpp}`, `client/shaders/spacewarp_depth.frag.glsl`, `tests/test_spacewarp_depth_receiver.cpp` ([07-stage2-client-real-depth.md](07-stage2-client-real-depth.md)).
  - Also re-read `depth_capture.{h,cpp}`, `depth_downsample.comp`, `spacewarp_codec.{h,cpp}` and the relevant Monado code (`comp_swapchain.c`, `comp_vk_client.c`) where Wave 3 depends on them.
- **Status:** `PASS`. One minor server issue was found and fixed (item 6). No correctness bug was found in the protocol, the shard path or the client.
- **Rules kept:** no `git commit/push/reset/checkout --`, no GitHub interaction. Index untouched: `git diff --cached | sha256sum` = `c71ea229…54ab98` (staged baseline `client/scenes/stream.{h,cpp}`, 47+/60−) before and after.

### Audit results

1. **Protocol & Boost.PFR wire layout (`wivrn_packets.h`).**
   - `headset_info_packet::space_warp` is `std::optional<{uint16 width, uint16 height}>` between `system_name` and `language`. Every existing initializer in `client/scenes/stream.cpp` uses designated initializers, so the insertion compiles everywhere (all 5 trees build).
   - `spacewarp_data_shard`: `uint64 frame_idx, uint16 shard_idx, uint16 total_shards, optional<header_t>, span<uint8_t> payload, data_holder data` (last, zero-copy). `header_t` is 2+2+8+8+4+1+1+1+1 = 28 B, no padding; the codec enums are `uint8_t`-based (`spacewarp_codec.h:31,39,46`).
   - Appended **last** in `to_headset::packets`, so all other variant indices are unchanged. Worst-case datagram 1412 B ≤ 1452 B IPv6 MTU and the 2048 B receive slot (measured by the test).
   - `protocol_version = 0xb04c9192c73e9108` (revision 2), re-measured. Server, dashboard and APK must be rebuilt together; `validate_headset_info()` refuses a reconnect with a different `space_warp`.
2. **Server shutdown / lifetime.**
   - `~wivrn_session` calls `compositor.disable_spacewarp_depth(true)` first; `~depth_capture` requests stop, joins `sender_thread`, then waits `compute_sem`/`copy_sem` up to `sem_seq`. The join is done outside `depth_mutex`, and the sink never takes `depth_mutex` or `spacewarp_mutex`, so no deadlock.
   - Member order in `wivrn_session.h`: `connection` (l.69) → `headset_info` (l.70) → `compositor` (l.74). The compositor (and its `depth_cap`) is destroyed before the connection the sink uses.
   - `layer_commit()` pins a `shared_ptr<depth_capture>` across the dual-semaphore `waitSemaphores`, so a concurrent disable can only make the last reference drop inside `layer_commit()`. That is safe.
   - `pause_session()` joins the depth sender before `reconnect()` resets the sockets; forced mode only clears the sink (debug only, documented).
   - The app depth swapchain layout read by the compute shader (`eShaderReadOnlyOptimal`) matches Monado: `comp_swapchain.c:451` initial transition and `comp_vk_client.c:760` release barrier both use `SHADER_READ_ONLY_OPTIMAL`.
3. **UDP sharding & discontinuity format (`spacewarp_sharding.h`, `send_spacewarp_depth`).**
   - Discontinuity-only = exactly one shard `{shard_idx = 0, total_shards = 1, header.uncompressed_size = 0 (forced), width = height = 0, payload = {}}`. Normal frames: `ceil(size / 1360)` shards, header on shard 0 only; > 256 shards or empty non-discontinuity payload → dropped with a warning; TCP-only uses one shard (capped at `0x7fff0000`).
   - Thread safety: `send_stream()` is called on the `depth_sender` thread concurrently with the video senders: UDP uses `thread_local` packet/encrypter + atomic IV, TCP takes the socket mutex. In-place encryption only touches the sender thread's own `compressed` scratch buffer, one byte per shard. Errors are swallowed, like the video encoder.
4. **Client receiver (`spacewarp_depth_receiver`).**
   - Per-shard checks (`total_shards` in `[1, 256]`, `shard_idx < total_shards`, slot `total_shards` match) run before storage. The duplicate guard `if (slot->shards[idx]) return;` runs **before** `++received_count`; a 16-entry finished ring blocks late duplicates from re-publishing.
   - `classify_header()` checks W/H in `[16, 1024]`, precision `[10, 16]`, `uncompressed_size == 4·W·H`, `isfinite` + `near > 0` + `far > near` for both eyes, known format, supported compression. A discontinuity-only marker is exactly `uncompressed_size == 0 && total == 1 && idx == 0 && flag && payload.empty()`.
   - Network thread does no decompression: decode is on `depth_decoder`, the queue is bounded to 2 (drop-oldest), and the pool is reused via `use_count() == 1`. `lookup()` takes only `ring_mutex` for O(1) and never waits; the render thread falls back to constant depth + `FRAME_SKIP_BIT` when the frame is missing or late and the stream was active within 500 ms.
5. **Client `stream_spacewarp` real-depth pass.**
   - **In-flight hazard: none.** `stream.cpp` has a single `command_buffer` + `fence`, and `render()` waits on the fence (`stream.cpp:1109`) before `ensure_spacewarp()` (l.1168) and before `record()` (l.1512), which is where `prepare_depth_slot()` memcpys into the staging buffer and may destroy/reallocate the image. `on_unfocused()` calls `renderer->wait_idle()` before `spacewarp.reset()`. The 2-slot double buffer is a second safeguard.
   - The repeated-frame slot reuse keys on `(frame_ptr, frame_idx, W, H)`, so a recycled pool object carrying a new `frame_idx` is never mistaken for old content.
   - Ordering: CPU-side prepare → resolve both framebuffers → `record_depth_upload()` (UNDEFINED→TRANSFER_DST, `copyBufferToImage` with `layerCount = 2` tight planar, TRANSFER_DST→SHADER_READ_ONLY) **outside** any render pass → per-eye render passes. No command is recorded before something that can throw.
   - `pc.mv_scale.w = const_ndc_z = 0.0f` whenever `depth_mode != constant_meters`. `depth_mode` is real only if `real_depth` is non-null, which is exactly when `depth_slot` is non-null. A failed slot allocation resets both and permanently falls back to constant depth.
   - **Depth un-quantization is exact:**
     - server log: `u = log2(z/zn) / log2(zf/zn)`; client: `d = zn·exp2(raw·log2(zf/zn))`;
     - server standard: `u = zf(z−zn) / (z(zf−zn))`; client: `d = zn·zf / (zf − raw(zf−zn))`. This is algebraically the inverse and equal to `spacewarp_dequantize_depth`;
     - `raw` = bit-replicated `spacewarp_expand_to_unorm16` code / 65535.
   - Output Standard-Z uses the sanitized swapchain planes (`out_*`), separate from the encode planes (`enc_*`). MV is `(cur_ndc − prev_ndc) · mv_scale.xyz`, the same sign and `spacewarp_mv_flip` convention as the Stage 1 `spacewarp.frag`.
   - **No regression at `fps_divider == 1`:** `ensure_spacewarp(false)` destroys `stream_spacewarp` (after the fence wait), and the server only streams with `fps_divider > 1` or `WIVRN_FORCE_DEPTH_CAPTURE=1`.
   - **No regression without `XR_FB_space_warp`:** `info.space_warp` stays `nullopt`, `depth_receiver` is never created (the shard handler null-checks it), and the server never creates a networked capture.
6. **Issue found & fixed (minor, server, perf):** the `compositor` constructor creates a **sink-less** `depth_capture` when `external_depth.enabled` is set in the config. Before the fix, `update_spacewarp_depth()` only disabled capture if `spacewarp_active_dims` was set, so with a headset that does not advertise `space_warp` (or before the first enable) the idle capture stayed alive. With `fps_divider > 1` that headset paid a GPU downsample dispatch and an extra `layer_commit()` semaphore wait every frame, for output that was thrown away. This contradicted 06 §3.1 ("replaces any capture the compositor constructor created").
   - Fix in `server/driver/wivrn_session.cpp` `update_spacewarp_depth()`: `else if (not compositor.depth_capture_forced() and compositor.has_depth_capture()) compositor.disable_spacewarp_depth();`.
   - Forced profiling mode (`WIVRN_FORCE_DEPTH_CAPTURE=1`) is intentionally left alone, so its `WIVRN_SPACEWARP_LOG_DEPTH` sink survives.
   - Rebuilt `build-server` and `build-dashboard` cleanly after the fix.
7. **Noted, not changed (by design or pre-existing):**
   - A server-side frame-id jump back of < 1024 makes the receiver drop frames as stale until ids catch up. In practice frame ids only restart with a new `scenes::stream`, which creates a new receiver.
   - If `copy_sem` wait times out (1 s GPU hang), the slot is released while GPU work may still be pending. This only happens on a GPU hang.
   - Depth image vertical orientation still needs on-device confirmation (07 §8).
   - **Doc correction:** 07 §7 step 4 implies `WIVRN_FORCE_DEPTH_CAPTURE=1` is enough for the mock producer. It is not. `compositor::configure_spacewarp_depth()` only creates the `external_depth_receiver` when `config.json` has `"external-depth": {"enabled": true}`. The correct recipe is in `PROGRESS.md` §6.3.

### Build matrix (after the fix)
| Tree | `WIVRN_WERROR` | Command | Result |
|---|---|---|---|
| `build-server` | ON | `cmake --build build-server` | **PASS**, exit 0, 0 WiVRn warnings (only the existing Monado `solarxr_device.c:266` `-Wstringop-overflow` at LTO link) |
| `build-client` | ON | `cmake --build build-client` | **PASS**, exit 0, 0 warnings |
| `build-dashboard` | **OFF** (cache) | `cmake --build build-dashboard` | **PASS**, exit 0, 0 WiVRn warnings |
| Android Debug arm64-v8a | ON | `ninja -C .cxx/Debug/176o5b2l/arm64-v8a` | **PASS**, exit 0, 0 warnings |
| Android RelWithDebInfo arm64-v8a | ON | `ninja -C .cxx/RelWithDebInfo/4u1im2a3/arm64-v8a` | **PASS**, exit 0, 0 warnings |
| Monado | — | `XRT_FEATURE_OPENXR_LAYER_DEPTH` | `ON` in `server/CMakeLists.txt:55`, `build-server/CMakeCache.txt` and `xrt_config_build.h:94` |

### APK packaging
- Command: `env ANDROID_HOME=$HOME/Android/Sdk JAVA_HOME=$HOME/.jdks/jbr-21.0.11 ./gradlew assembleDebug --offline` (JBR 21; the system JDK 25 fails with Gradle 8.13, see `ENV-and-build-guide.md`).
- Result: **BUILD SUCCESSFUL in 43 s**, 40 tasks (39 executed). No dependency downloads were needed offline. The only warnings are javac source/target 8 deprecation notices.
- Output: `build/outputs/apk/debug/WiVRn-debug.apk`, **49,822,945 B** (47.5 MiB), sha256 `ebfce90ad4af8c5060365f1164242f6569581bf13b3a2adf9b11d1534ed58d84`.
- Contents check: `lib/arm64-v8a/libwivrn.so` (14,043,272 B) embeds `spacewarp.vert`, `spacewarp.frag`, `spacewarp_depth.frag` and the `real-depth pipeline ready` log string.

### Tests (all compiled with `-Werror`, all exit 0)
| Suite | Result |
|---|---|
| `tests/test_spacewarp_codec.cpp` (`-Wall -Wextra -Wpedantic -Wundef -Werror -lz`) | `ALL spacewarp_codec unit assertions PASSED!`. `room_384_12b` 11,787 B (50.04×, 9 shards, 4.24 Mbps @45 fps, enc 0.37 / dec 0.38 ms); `vr_crowd_384_12b` 49,898 B (11.82×, 37 shards, 17.96 Mbps); `noisy_worst_384_12b` 224,194 B (165 shards, 80.7 Mbps, still < 256 shards) |
| `tests/test_external_depth.cpp` + `tools/mock_external_depth.py` | `ALL external_depth IPC unit & integration tests PASSED!` (7 valid + 1 discontinuity via mock, rejection-path timeouts, seqlock stress 250/2966 tear-free) |
| `tests/test_spacewarp_sharding.cpp` | `ALL spacewarp sharding tests PASSED`, `protocol_version = 0xb04c9192c73e9108`, worst-case datagram 1412 B |
| `tests/test_spacewarp_depth_receiver.cpp` | `ALL spacewarp_depth_receiver tests PASSED` (9 groups; the decode-failure warning and frame-index-reset info lines are expected) |

Exact commands are in `PROGRESS.md` §5.

---

## 2026-12-19 — Pre-Validation Fixes & Dual-Repo E2E Audit (`qa-verifier`, board #34, #36)

- **Scope:**
  - WiVRn (`wivrn-sync-fix`, #34): [external_depth.h](file:///home/yuzu/Android/WiVRn/server/driver/external_depth.h), [external_depth.cpp](file:///home/yuzu/Android/WiVRn/server/driver/external_depth.cpp), [compositor.cpp](file:///home/yuzu/Android/WiVRn/server/compositor/compositor.cpp), [stream_spacewarp.cpp](file:///home/yuzu/Android/WiVRn/client/scenes/stream_spacewarp.cpp), [test_external_depth.cpp](file:///home/yuzu/Android/WiVRn/tests/test_external_depth.cpp), [08-pre-validation-fixes.md](08-pre-validation-fixes.md).
  - DXVK (`dxvk-fix-build`, #36): `/home/yuzu/项目/vrchat-dfr-linux/patches/dxvk/0003-dxvk-Add-WiVRn-depth-export-sources.patch`, rebuilt DLLs in `/home/yuzu/项目/vrchat-dfr-linux/dist/dxvk-v3.1.1-235-gf90f1bf1-GE-Proton11-14/`, Wine E2E logs in `/tmp/vrchat-dfr-e2e/wivrn-depth/`, [09-dxvk-fix-and-e2e-report.md](09-dxvk-fix-and-e2e-report.md).
- **Status:** `PASS` — zero defects found in either repository; ready for Quest 3 + VRChat on-device testing.
- **Rules kept:** read-only on all source/patch files; no git state changes; pre-existing staged baseline `client/scenes/stream.{h,cpp}` (`47+/60−`) verified byte-identical (`git diff --cached | sha256sum` = `c71ea2291b829463dd076d1f9ba6923274b7af651c5e9f50311720d97154ab98`).

### 1. WiVRn Pre-Validation Fixes Audit (`wivrn-sync-fix`)

1. **Frame-N External-Depth Alignment (`server/compositor/compositor.cpp`):**
   - Verified `external_depth->update_server_state(cur_frame_id, now_ns, fps_div)` (`compositor.cpp:593-599`) and Priority 1 native OpenXR depth (`native_depth` / `native_depth_misaligned`, `605-621`) remain **before** `comp_frame_clear_locked(&frame.rendering)` (`647`) while Monado pins app depth swapchains.
   - Verified `prev_compositor_frame_id` is captured (`591`) strictly before `last_compositor_frame_id = cur_frame_id` (`639`).
   - Verified Priority 2 external depth acquisition (`wait_and_try_acquire_frame(prev_compositor_frame_id, 2500us, ext_depth_scratch)`) is deferred until **after** `vk.device.waitSemaphores(*sem)` succeeds (`687-738`), re-checking `if (depth_cap and external_depth)` under `depth_mutex` (`690`) to guard against concurrent disable/reconfigure, and emitting a discontinuity marker on `vk::Result::eTimeout` when `last_depth_source == external_ipc` (`661-666`).
   - Verified **0 µs added video encoder latency**: `encoder->present_image(...)` and `encode_request.exchange(i); encode_request.notify_all();` execute at `562-573`, and `encoder_work()` (`824-855`) never touches `depth_mutex` or `external_depth`.
2. **Condvar Bounded Wait & Shutdown Safety (`server/driver/external_depth.{h,cpp}`):**
   - Verified `try_acquire_frame()` signature and semantics are unchanged.
   - Verified `wait_and_try_acquire_frame()` (`381-431`) snapshots `seen_gen = udp_notify_gen` under `udp_cv_mutex` *before* the initial `try_acquire_frame()` call (and refreshes `seen_gen` under the lock before each retry), eliminating lost wakeups on concurrent `WVDP` pings.
   - Verified **zero wait when no producer exists**: `try_acquire_frame()` returns `no_producer` immediately (`st != no_new_frame` short-circuits, plus defense-in-depth `has_producer` check).
   - Verified lock hierarchy is strictly acyclic (`depth_mutex` → `udp_cv_mutex` leaf lock) and `~external_depth_receiver()` (`149-160`) sets `udp_stopping = true` under `udp_cv_mutex`, calls `udp_cv.notify_all()`, then calls `udp_thread.request_stop()` and `join()` with `udp_thread` declared after `udp_cv` and `slot_rx` (`external_depth.h:228-235`).
3. **Client `out_near_z` Precision Refinement (`client/scenes/stream_spacewarp.cpp`):**
   - Verified `min_out_near = (depth_format_ == vk::Format::eD16Unorm) ? 0.05f : 0.02f;` (`1003`) clamps only OpenXR Depth Swapchain `cur_near_z[v]` (`out_near_z`, consumed consistently by `XrCompositionLayerSpaceWarpInfoFB::nearZ` at `1234` and `history.near_z` at `1250`).
   - Verified `enc_near_z = real_depth->near_z[view]` (`1161`) is 100% untouched, so `client/shaders/spacewarp_depth.frag.glsl:53-74` still decodes exact linear meters (including VRChat's `0.001 m` near clip) before clamping to `[out_near_z, out_far_z]`.
4. **Independent Builds, APK & Unit Tests (WiVRn):**
   - All 5 native build trees independently verified clean (exit 0, 0 WiVRn warnings): `build-server` (`wivrn-server` mtime `18:35:40`), `build-client` (`18:36:00`), `build-dashboard` (`18:36:08`), Android Debug (`18:36:09`), Android RelWithDebInfo (`18:36:17`). `nm -C` confirms `external_depth_receiver::wait_and_try_acquire_frame` linked into both `build-server/server/wivrn-server` and `build-dashboard/server/wivrn-server`.
   - `build/outputs/apk/debug/WiVRn-debug.apk` verified fresh (`63,877,893 B`, `2026-12-19 18:37:24 +0900`, sha256 `c3eb2302e50c8cf32c91d046b153f581d6efe4645fd1bb919f3eb0856ddfa413`, newer than all edited sources; `lib/arm64-v8a/libwivrn.so` `14,043,288 B` embeds `spacewarp_depth.frag` and `XR_FB_space_warp real-depth pipeline ready`).
   - All 4 standalone tests independently compiled with `-Werror` and executed — **ALL PASS**:
     - `test_spacewarp_codec` — PASS (`room_384_12b` 50.04×, 4.24 Mbps @45 fps).
     - `test_external_depth` — PASS (mock integration, edge/timeout cases, 250/2189 tear-free stress, UDP `no_producer=0us` / `udp_wake=1574us (seq=2)` / `bounded_timeout=2050us`, SHM-only `no_producer=0us` / `shm_poll=1206us (seq=2)`).
     - `test_spacewarp_sharding` — PASS (`protocol_version = 0xb04c9192c73e9108`, worst-case datagram 1412 B).
     - `test_spacewarp_depth_receiver` — PASS (all 9 groups).

### 2. DXVK Patch, Build & Vulkan-Validated E2E Audit (`dxvk-fix-build`)

1. **Patch Diff & Repo Cleanliness (`/home/yuzu/项目/vrchat-dfr-linux`):**
   - `git -C /home/yuzu/项目/vrchat-dfr-linux status -s` shows **only** `M patches/dxvk/0003-dxvk-Add-WiVRn-depth-export-sources.patch`; `dxvk/` submodule is completely clean at `0cfe0898`.
   - `git diff` confirms the exact `&& (!m_slots[i].buffer || !m_slots[i].buffer->isInUse(DxvkAccess::Write))` guard in `DxvkWivrnDepth::beginCapture()`, cleanly regenerated with updated diffstat (`705` → `707`, `1187` → `1189`) and full-index blob hash, matching `09-dxvk-fix-and-e2e-report.md` byte-for-byte.
2. **DLL Freshness & Checksums:**
   - Patch `0003` mtime: `2026-12-19 18:36:14.845 +0900` (`40,308 B`).
   - Rebuilt `dist/dxvk-v3.1.1-235-gf90f1bf1-GE-Proton11-14/d3d11.dll`: `23,956,504 B`, mtime `2026-12-19 18:41:24.765 +0900`, sha256 `5813828bef42a4712f3219401853b12b1e148ba966765138b4ccd848be7007e9` (strictly post-patch).
   - Rebuilt `dist/dxvk-v3.1.1-235-gf90f1bf1-GE-Proton11-14/dxgi.dll`: `19,953,884 B`, mtime `2026-12-19 18:41:24.771 +0900`, sha256 `55a824b9368623e8ff70f9ad532c84300604f99cc3fa6d897ce79c6f08acbef6` (strictly post-patch).
3. **E2E + Gaze VRS + Vulkan Validation Verification (`--with-vrs --validate`):**
   - Independently checked `/tmp/vrchat-dfr-e2e/wivrn-depth/*` artifacts (mtime `18:41:51`–`18:42:04`, strictly post-DLL build): all 4 cases (`reversed-1x-noflip`, `reversed-4x-noflip`, `standard-1x-noflip`, `reversed-4x-flip`) loaded `DXVK: v3.1.1-235-gf90f1bf1-GE-Proton11-14-dfr.c83b028+`, logged `WivrnDepth: first depth frame published to WiVRn` concurrently with `GazeVRS: promoted stereo pass ... coarse rate 2x2`, and produced `0 B` `validation.log` (0 Vulkan validation errors or warnings).

---

## 2026-12-19 — Stage 2+3 Mock External Depth E2E on Quest 3 & `-O0` Decode Optimization

- **Device & Live Setup:** Quest 3 (`192.168.1.48:5555`), `wivrn-server` daemon (`build-server/server/wivrn-server`, `external-depth.enabled=true`), `/dev/shm/wivrn_ext_depth` (`4,194,688 B`), `384×384` per eye, `12-bit`, `d16_log_depth` (`format=1`), `zlib_med_bs` (`compression=2`), `udp=9022`, `fps_divider=2` (`60/120 Hz`, `VSnc=2`).
- **Run 1 (before fix — Debug APK compiled `spacewarp_codec.cpp` at `-O0`):**
  - Command: `python3 tools/mock_external_depth.py --pattern ramp --fps 60 --frames 600` (59.8 fps, `seq=599`, `server_frame=85473`).
  - Server (`task-276.log:634,645`): logged `External depth: receiving frames (384x384, 12-bit) from producer` and `timed out after 200 ms`.
  - Quest 3 (`19:22:45.189` / `19:22:55.189` / `19:23:05.185`):
    - `real=0 marker=13 missing=560 idle=27 forced=0 | rx shards=40146 dup=0 invalid=0 stale=0 decoded=348 failed=0 evicted=0 queue_drop=251`
    - `CPU%` climbed `0.47 → 0.76–0.80`; `VrApi ASW` dropped `120 → 0` during the run and recovered to `120` once stopped; clean fallback to `idle=600`.
  - **Root cause:** `.cxx/Debug/*/arm64-v8a/build.ninja` compiled `common/spacewarp_codec.cpp` without optimization (`-O0`), so `med_zigzag_split_decode()` took ~28.7 ms/frame (> 16.67 ms 60 fps budget), causing 3–4 frames latency and `lookup(frame_idx)` misses. The 13 discontinuity markers bypassed decode and matched `frame_idx` directly (`marker=13`), proving protocol/SHM/alignment worked. Also verified `ramp` compresses to `89,906 B` (67 shards/frame) due to non-periodic `log2` dither residuals, vs `boxes` `5,795 B` (5 shards/frame).
- **Fixes Applied (details in [08-pre-validation-fixes.md](08-pre-validation-fixes.md) §8):**
  - `common/CMakeLists.txt`: `set_source_files_properties(spacewarp_codec.cpp PROPERTIES COMPILE_OPTIONS "-O3")` (for `NOT MSVC`; verified `-O3` in active `.cxx/Debug/1l3c301h/arm64-v8a/build.ninja`).
  - `common/spacewarp_codec.cpp`: branch-free `med_zigzag_split_decode` (separate row-0 / col-0 / interior MED loops, hoisted `prev_row`, expand lambda branched outside pixel loop).
  - `client/scenes/spacewarp_depth_receiver.{h,cpp}` & `client/scenes/stream.cpp`: added `decode_time_ns` / `avg_decode_us=` telemetry (staged baseline `c71ea229…54ab98` untouched).
  - `tools/mock_external_depth.py`: vectorized `--pattern boxes` row templates (`0.089 ms/frame`, `589,824 B`).
- **Tests & APK:**
  - `tests/test_spacewarp_codec.cpp` (`-O2 -Werror`): **ALL PASS** (`room_384_12b` enc 0.36 ms / dec 0.34 ms).
  - `tests/test_spacewarp_depth_receiver.cpp` (`-O2 -Werror`): **ALL PASS** (9 groups, 0 warnings).
  - Rebuilt & installed APK (`./gradlew assembleDebug --offline`, 18 s): `63,880,021 B`, mtime `2026-12-19 19:28:32 +0900`, sha256 `c98b291dc3a2af8b5717ec1b64319b58a1594fdbb191990aa482c7c4dcacebd8`.
- **Run 2 (after fix — `--pattern boxes --fps 65 --frames 650`, realistic 5 shards/frame):**
  - Mock: `64.8–65.3 fps`, `seq=731..1121`, `server_frame=110215..110577`.
  - Server (`task-276.log:713-714`): receiving frames → clean 200 ms timeout fallback.
  - Quest 3:
    - `19:29:44.445 / .460`: `XR_FB_space_warp: allocated real-depth upload slot 384x384 x2 layers`
    - `19:29:52.229`: **`real=468 marker=0 missing=1 idle=131 forced=0 | rx shards=2345 dup=0 invalid=0 stale=0 decoded=469 failed=0 evicted=0 queue_drop=0 avg_decode_us=2914`**
    - `19:30:02.230`: **`real=133 marker=12 missing=28 idle=427 forced=0 | rx shards=3017 dup=0 invalid=0 stale=0 decoded=601 failed=0 evicted=0 queue_drop=0 avg_decode_us=2912`** (total **601/601 decoded frames hit real depth**, 2.91 ms avg decode, ~10× speedup!)
    - `VrApi` steady during run: `FPS=60/120–61/120, VSnc=2, ASW=117–121, Early=0, Stale=0, App=4.00–4.18ms, GPU%=0.53–0.54, CPU%=0.48–0.53`, 0 `DiscardFrame`, clean return to `idle=600` (`19:30:12.231`).
- **Run 3 (after fix — `--pattern ramp --fps 65 --frames 325`, 90 KB / 67 shards/frame worst-case stress):**
  - Mock: `63.7–64.8 fps`, `seq=1378..1508`, `server_frame=112860..112980`.
  - Server (`task-276.log:715-716`): receiving frames → clean 200 ms timeout fallback.
  - Quest 3 (cumulative delta over Run 2: `+20,112 shards`, `+300 decoded`):
    - `19:30:32.234`: **`real=221 marker=0 missing=1 idle=378 forced=0 | rx shards=17891 dup=0 invalid=0 stale=0 decoded=822 failed=0 evicted=0 queue_drop=0 avg_decode_us=3463`**
    - `19:30:42.231`: **`real=79 marker=12 missing=28 idle=481 forced=0 | rx shards=23129 dup=0 invalid=0 stale=0 decoded=901 failed=0 evicted=0 queue_drop=0 avg_decode_us=3594`** (**300/300 real-depth hits**, derived `ramp`-only avg decode ≈ **4.96 ms**, `failed=0, invalid=0, dup=0, stale=0, evicted=0, queue_drop=0`).
    - `VrApi` steady during run: `FPS=60/120–61/120, VSnc=2, ASW=116–121, Early=0, Stale=0, App=3.56–4.20ms, GPU%=0.52–0.54, CPU%=0.53–0.59`, 0 `DiscardFrame`.

---

## 2026-12-19 — Stage 3 Live VRChat Tests #1 & #2 (Transport Verified, All-4095 Depth Investigation)

- **Test #1 (`18:41:24` DLLs, before `pre_clear` fix):**
  - Live VRChat → DXVK → SHM → WiVRn Server → Quest 3 transport/decode verified (`real=600 marker=0 missing=0 idle=0 | rx shards=119100 dup=0 invalid=0 stale=0 decoded=11793 failed=0 evicted=0 queue_drop=0 avg_decode_us=3115`, `FPS=60/120, VSnc=2, ASW=120`).
  - `/dev/shm/wivrn_ext_depth` slots contained **100.0% `4095` (`1000.0 m`)** (`0/294,912` non-4095). Proton forced `DXVK_LOG_LEVEL=none`, hiding DXVK logs.
- **Pre-Clear + `DepthImageTrack` + `.status` Rebuild (`19:53:49` DLLs):**
  - Updated `patches/dxvk/0003` (`57,839 B`) and `0004` (`11,825 B`): per-image `depthWrites` tracking, `wivrnDepthBeforeClear()` staging before clears/discards, and host-visible `.status` file bypassing `DXVK_LOG_LEVEL=none`.
  - Built `d3d11.dll` (`23,983,356 B`, sha256 `2ceebb99…8ae8b1f`) and `dxgi.dll` (`19,980,736 B`, sha256 `f3502cc5…6c052dc3`).
  - **8/8 Wine + Gaze VRS + Vulkan Validation E2E PASS (`0 B` `validation.log`):** 4/4 standard `test-wivrn-depth-e2e.sh --with-vrs --validate` (`via=submit`) + 4/4 pre-clear probe (`/tmp/wivrn-preclear-e2e/d3d11_preclear_probe.cpp`, `via=pre_clear`).
  - Installed into `proton-ge-11-14-rtsp-se4-p13`; `proton.py doctor` → `v3.1.1-235-gf90f1bf1-GE-Proton11-14-dfr.c83b028+`, `No problems found.`.
- **Test #2 (`20:01` live VRChat, RX 7900 RADV, `19:53:49` DLLs):**
  - Quest 3 (`20:01:24.758`): `SpaceWarp depth: real=599 marker=1 missing=0 idle=0 forced=0 | rx shards=502948 dup=0 invalid=0 stale=0 decoded=86027 failed=0 evicted=0 queue_drop=0 avg_decode_us=3072`.
  - `VrApi`: `FPS=60/120–61/120, VSnc=2, ASW=112–121, Type=App, App=4.03–4.50ms, GPU%=0.81–0.83, CPU%=0.54–0.62`.
  - `/dev/shm/wivrn_ext_depth.status`: `captured=270 published=270 pre_clear=0 submit=270 dropped=0 no_slot=0 inactive=0 latency_ms_avg=7.16507 latency_ms_max=9.92`, `chosen=8256x4324 layers=1 samples=1 fmt=97 dfmt=130 reversed=1 dw=742 via=submit`, `last_frame_passes=13` (`pass[0..1]` `fmt=0 img=1940215264 cleared=1 cval=0 dw=326→465`; `pass[2..10]` `fmt=97 img=8197015952 cleared=0 dw=250→742`; `pass[11]` `8256x4324 fmt=43 dw=1`; `pass[12]` `1631x805 fmt=43 dw=0`).
  - `/dev/shm/wivrn_ext_depth`: all 4 slots (`fseq=88930..88933`) still `non4095=0/294912 (0.0%)`, `zero=0`, all quantiles `4095`. User reported controller laser ray artifacts persist (expected while depth is constant `1000 m`).
- **Next step:** see [10-vrchat-depth-debug-handoff.md](10-vrchat-depth-debug-handoff.md) for the 4 root-cause suspects and one-shot diagnostic patch plan.

---

*(Stage 2+3 mock real-depth pipeline verified end-to-end on Quest 3; VRChat transport verified; debugging all-4095 SHM depth — see [10-vrchat-depth-debug-handoff.md](10-vrchat-depth-debug-handoff.md).)*


