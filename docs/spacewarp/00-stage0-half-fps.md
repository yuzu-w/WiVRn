# Stage 0: Half-FPS (`fps_divider > 1`) Compatibility with `late_frame_selection` & `late_latch`

- **Status**: `DONE` (code implemented & build-verified; pending on-device Quest 3 hardware validation)
- **Timestamp**: `2026-12-19T15:45:17+09:00` (`2026-12-19T06:45:17Z`)
- **Owner**: `stage0-dev`
- **Base Commit**: `f3c19410d0160e2b86305fea99d7988a5636da48` (`main`: `server: expose external gaze via XR_EXT_eye_gaze_interaction`) + pre-existing staged local diff in `client/scenes/stream.{cpp,h}`
- **Plan Reference**: `docs/PLAN-spacewarp.md` (Sections 2 and 4 Stage 0)

---

## 1. Verified Code Facts & Discrepancies vs `docs/PLAN-spacewarp.md`

### 1.1 Verified Code Facts (HEAD `f3c19410` + Baseline Diff)

| Fact | Verified Location | Result |
|---|---|---|
| UI "Application SpaceWarp" toggle sets `config.fps_divider` (`1` or `2`), requires fixed refresh rate (`preferred_refresh_rate != 0`) and `XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME` with `rates.size() > 1` | `client/scenes/gui_settings.cpp:291-304` | Confirmed |
| Selecting "Auto" refresh rate forces `config.preferred_refresh_rate = 0; config.fps_divider = 1;` and triggers `on_streaming_changed()` | `client/scenes/gui_settings.cpp:245-257` | Confirmed |
| `fps_divider` CAN be toggled **live mid-stream** (the `##spacewarp` setting is NOT gated by `not ctx.in_game`), immediately sending `from_headset::settings_changed` | `client/scenes/gui_settings.cpp:299-301`, `client/scenes/stream_gui.cpp:441-466` | **Clarification (see §1.2)** |
| Server sets compositor framerate to `preferred_refresh_rate / fps_divider` on connect, on live `settings_changed`, and on `refresh_rate_changed`; reports `frame_rate * fps_divider` as display refresh rate | `server/driver/wivrn_session.cpp:508-512, 540-548, 909-912`; `server/compositor/compositor.cpp:535-541, 803-811` | Confirmed |
| Server does **not** resend `to_headset::video_stream_description` on live `settings_changed` (only on compositor init & `resume()`) | `server/compositor/compositor.cpp:645-656, 750, 803-811, 832` | Confirmed (`application::get_config().fps_divider` is the authoritative client source) |
| Client previously only read `config.fps_divider` once in `stream::create()` (`info.settings.fps_divider = config.fps_divider`) and never in the render loop | `client/scenes/stream.cpp:278` | Confirmed |
| Quest 3 (`device == "eureka"`) enables `decoder_low_latency`, `nonblocking_gpu_query`, `late_frame_selection`, `late_latch_safety_us = 1500`, `late_latch_compositor_margin_us = 9000`, `boost_thread_priority`; inherits `discard_frame = true`, `late_latch_adaptive = true` | `client/hmd_traits.cpp:131-142`, `client/hmd_traits.h:58-67` | Confirmed |
| PICO (`manufacturer == "Pico"`) sets `discard_frame = false` and `view_locate = false`, leaving `late_frame_selection = false` and `late_latch_safety_us = 0` | `client/hmd_traits.cpp:176-203`, `client/hmd_traits.h:58-67` | Confirmed |
| Client decoder array size is `decoder_count = view_count + 1` (left, right, optional alpha) | `client/scenes/stream.h:63-64` | Confirmed |
| `CHECK_XR` checks `XR_SUCCEEDED(result)`, so `XR_FRAME_DISCARDED` (`+9`) returned by double `xrBeginFrame` is accepted without error | `client/xr/check.h:30-36`, `client/xr/session.cpp:146-154` | Confirmed |
| Server `pacer::on_feedback` explicitly ignores repeated-frame feedbacks (`feedback.times_displayed > 1`) | `server/compositor/pacer.cpp:128-131` | Confirmed |

### 1.2 Discrepancies & Important Refinements vs `docs/PLAN-spacewarp.md`

1. **Pre-existing local diff is staged in the git index**:
   - `git status -s` initially showed `M  client/scenes/stream.cpp` and `M  client/scenes/stream.h` (staged in index via `git diff --cached`, zero unstaged working-tree edits). Our Stage 0 changes sit cleanly as unstaged working-tree edits (`MM`), preserving the staged baseline diff 100% intact.
2. **Returning early ONLY in `before_wait_frame()` (Plan §4 Stage 0 item 2 Step 1) is insufficient**:
   - If `late_latch_begin_frame()` and `late_latch_end_frame()` still execute while `fps_divider > 1`, two bugs occur:
     1. Skipped frames (`render_frame == false`, where `submit_time` is never set) record ~0.2 ms CPU durations into `work_times[]`, corrupting `work_p99`, and inflate `window_repeats` to ~50%.
     2. Because `target_display_time == 0`, `slot_rejected` is permanently `false` (`late_ratio == 0 < skip_ratio_low`), while `frames_total` keeps advancing past `warmup_frames` (450). As a result, `late_latch_end_frame()` **silently erodes `extra_safety` from `2000us` down to `0us`**! When the user toggles `fps_divider` back to `1` mid-stream, `late_latch` wakes immediately with no warmup, a polluted `work_p99`, and `extra_safety == 0`, causing an immediate burst of rejected slots and stutters.
   - **Fix implemented**: Bypass `before_wait_frame()`, `late_latch_begin_frame()`, and `late_latch_end_frame()` whenever `fps_divider > 1`, guard `late_latch.submit_time` with `if (late_latch.timing)`, and reset `late_latch` state cleanly on any divider transition and on `on_focused()`.
3. **Live mid-stream toggling of `fps_divider` is supported by the existing UI**:
   - `gui_settings.cpp:291-304` allows toggling `Application SpaceWarp` (and switching Refresh Rate to `Auto`, which resets `fps_divider = 1`) while connected. Reading `application::get_config().fps_divider` dynamically via `sync_fps_divider()` ensures immediate synchronization with the server without reconnecting.
4. **`query_pool_filled` invariant on skipped frames**:
   - Previously, `query_pool_filled = true;` was executed unconditionally at the bottom of `render()` (outside `if (render_frame)`). Moving it directly after `queue.lock()->submit(submit_info, *fence);` inside `if (render_frame)` enforces that `query_pool_filled` is only set when timestamp queries were actually submitted to the GPU.

---

## 2. Preserved Pre-Existing Uncommitted Baseline Diff

Before applying any Stage 0 edits, `git diff --cached client/scenes/stream.cpp client/scenes/stream.h` contained the following staged modifications on top of `f3c19410` (all **100% preserved**):

- **`client/scenes/stream.h`**:
  - Removed `std::optional<std::array<wivrn::to_headset::foveation_parameter, view_count>> last_foveation;` (previously used to size the swapchain before frame selection).
- **`client/scenes/stream.cpp`**:
  - Hoisted `pre_max_width` / `pre_max_height` before `session.begin_frame()`, calling `ensure_swapchain(foveation_center.is_cropped(fov, valid_fov), pre_max_width, pre_max_height)` before `begin_frame()`.
  - Changed `auto now = instance.now();` to `XrTime now = 0;` and moved `now = instance.now();` inside `select_frames()` after `common_frame()` (and after `swapchain.wait()` in the late-selection path) so `feedback.blitted` is never earlier than `received_from_decoder`.
  - Removed the local `ensure_swapchain` lambda and `last_foveation` dependency, unifying on member `scenes::stream::ensure_swapchain(bool cropped, uint32_t width, uint32_t height)`.
  - Simplified `late_selection` to `application::get_hmd_traits().late_frame_selection and swapchain` (which Stage 0 now extends with `and sync_fps_divider() == 1`).
  - Moved `foveation_center.update(fov, valid_fov, swapchain, frame_state.predictedDisplayTime)` before `swapchain.acquire()` in both `late_selection` and non-`late_selection` branches, merged the two `if (render_frame)` blocks, added `need_grow` guarding (`max > pre_max` and `swapchain < max`) + `foveation_center.needs_swapchain_recreation(new_cropped)` handling, and clamped `extents[i]` to `swapchain.width()`/`swapchain.height()`.

---

## 3. Exact Stage 0 Design & Modified Symbols

### 3.1 Files & Functions Modified

| File | Symbol / Line Range (post-edit) | Change |
|---|---|---|
| `client/scenes/stream.h` | `scenes::stream` private members (`L412-L414`) | Added `uint32_t active_fps_divider = 1;`, `uint32_t sync_fps_divider();`, `void reset_late_latch();` |
| `client/scenes/stream.cpp` | `scenes::stream::on_focused()` (`L464-L470`) | Calls `reset_late_latch()`, resets `last_display_time = 0` and `last_should_render = false`, and calls `sync_fps_divider()` so re-entering stream (or waking from >3s unfocused suspend) never carries stale late-latch or display-time state |
| `client/scenes/stream.cpp` | `scenes::stream::reset_late_latch()` (`L844-L848`) | Resets `late_latch = {}` (restoring `extra_safety = extra_safety_initial`, `work_count = 0`, `frames_total = 0`, `timing = false`, `sleep_duration = 0`, `target_display_time = 0`, etc.) and `compact_late_latch_sleep = 0` |
| `client/scenes/stream.cpp` | `scenes::stream::sync_fps_divider()` (`L850-L867`) | Reads `std::max<uint32_t>(1, application::get_config().fps_divider)`; on transition vs `active_fps_divider`, updates `active_fps_divider`, calls `reset_late_latch()`, and logs one clean transition message (`Half-rate mode enabled` / `Full-rate mode restored`) |
| `client/scenes/stream.cpp` | `scenes::stream::before_wait_frame()` (`L869-L888`) | After clearing `sleep_duration = 0` and `target_display_time = 0`, returns immediately if `sync_fps_divider() > 1` |
| `client/scenes/stream.cpp` | `scenes::stream::late_latch_begin_frame()` (`L918-L928`) | Returns immediately if `sync_fps_divider() > 1` |
| `client/scenes/stream.cpp` | `scenes::stream::late_latch_end_frame()` (`L930-L936`) | Returns immediately if `sync_fps_divider() > 1` (and immediately resets `late_latch` if `draw_gui()` toggled `fps_divider` during the frame) |
| `client/scenes/stream.cpp` | `scenes::stream::render()` (`L1298`) | `const bool late_selection = application::get_hmd_traits().late_frame_selection and swapchain and sync_fps_divider() == 1;` |
| `client/scenes/stream.cpp` | `scenes::stream::render()` (`L1459`, removed old `L1596`) | Moved `query_pool_filled = true;` right after `queue.lock()->submit(submit_info, *fence);` inside `if (render_frame)` |
| `client/scenes/stream.cpp` | `scenes::stream::render()` (`L1535-L1536`) | Guarded `late_latch.submit_time = std::chrono::steady_clock::now();` with `if (late_latch.timing)` |

### 3.2 Threading & Config Synchronization

- `before_wait_frame()`, `render()`, `on_focused()`, `draw_gui()` -> `gui_settings()`, `late_latch_begin_frame()`, `late_latch_end_frame()`, and `accumulate_metrics()` **all run strictly sequentially on `application_thread`** (`client/application.cpp:1818-1866`).
- Neither `network_thread` nor `tracking_thread` reads or writes `config.fps_divider`, `active_fps_divider`, or `late_latch`.
- Therefore reading `application::get_config().fps_divider` via `sync_fps_divider()` is race-free and stays 100% synchronized with both `stream::create()` (`stream.cpp:278`) and live `settings_changed` updates (`stream_gui.cpp:447`).

### 3.3 Edge-Case & Resource Safety Audit

| Area / Scenario | Audited Behavior & Guarantee |
|---|---|
| **`fps_divider == 1` zero-regression** | `active_fps_divider` starts at `1`. `sync_fps_divider()` returns `1` with zero state changes and zero log lines. `late_selection`, `before_wait_frame()`, `late_latch_begin_frame()`, `late_latch_end_frame()`, `submit_time`, and `query_pool_filled` execute identically to baseline. |
| **Swapchain acquire/release & Quest 3 flicker (`3076f871`)** | When `fps_divider > 1`, `late_selection == false`. `select_frames()` runs *before* `if (render_frame)`. On a repeated frame (`times_displayed >= 2`, non-interactable GUI, `discard_frame == true`), `render_frame == false` skips the entire `if (render_frame)` block: **zero `swapchain.acquire()`, zero `swapchain.wait()`, zero `swapchain.release()`**. The `3076f871` flicker (caused only by releasing an acquired unrendered image) cannot occur, and no swapchain image can leak. On rendered frames (`times_displayed < 2`), the `else` branch performs exactly 1 `acquire`, 1 `wait`, defoveate + submit, and 1 `release`. |
| **`xrBeginFrame` / `xrEndFrame` & `discard_frame` (Quest 3 vs PICO)** | **Quest 3 (`discard_frame = true`)**: On skipped frames, `session.begin_frame()` is called without `render_end()` (`xrEndFrame`). The next iteration's `session.begin_frame()` receives `XR_FRAME_DISCARDED` (accepted by `CHECK_XR` since `XR_SUCCEEDED(XR_FRAME_DISCARDED) == true`), informing the Quest compositor of true half-FPS submission. **PICO (`discard_frame = false`)**: `should_render()` short-circuits on `not discard_frame` and always returns `true`, so every `xrBeginFrame` is paired with `xrEndFrame` (zero unsupported double-`xrBeginFrame` calls). *(Stage 1 note: verify on PICO whether enabling `XR_FB_space_warp` auto-throttles `xrWaitFrame` to half-rate.)* |
| **Pre-`begin_frame` `ensure_swapchain` & cropped FOV (`XR_META_foveation_eye_tracked`)** | Before `begin_frame()`, `common_frame()` inspects the candidate frame without mutating `times_displayed`. On a repeated frame, dimensions and `cropped` match the existing swapchain, so `ensure_swapchain()` takes the `else` branch (`foveation_center.set_cropped()`, a no-op). When `render_frame == false`, `foveation_center.update()` is skipped and `foveation_center.take_packet()` (`foveation.cpp:371-377`) returns `std::nullopt` (explicitly designed not to resend stale center on skipped renders); `dummy_swapchain` is untouched. If a new frame with a changed resolution or crop mode arrives on a subsequent vsync, `times_displayed == 1 < 2` guarantees `render_frame == true` and handles recreation cleanly before `acquire()`. |
| **Vulkan `fence`, `command_buffer`, `query_pool`, and image barriers** | On skipped frames (`render_frame == false`), `device.resetFences(*fence)` and `queue.submit()` are not called, so `*fence` remains signaled and the next frame's `waitForFences` returns immediately without hanging. `command_buffer` remains in Vulkan *recording* state and is legally reset to *initial* state by `command_buffer.reset()` on the next frame (never *pending*). `query_pool` is not reset on GPU and retains the last rendered frame's valid timestamps; `query_pool_filled` is only set after `submit()`. Every frame reaching `render_frame == false` already had `times_displayed >= 2`, meaning its `eUndefined -> eGeneral` layout transition was already submitted on its first display (`times_displayed == 1`). |
| **In-stream GUI interaction** | When GUI is interactable (`settings`, `stats`, `applications`, `application_launcher`, `foveation_settings`), `should_render()` returns `true` on every vsync so the UI and laser pointer stay smooth at full refresh rate (90/120 Hz). When GUI is `hidden`, `compact`, or `overlay_only`, `is_gui_interactable() == false`, so skipped vsyncs are discarded cleanly while `read_actions()` and `plots_toggle` still execute every vsync outside `if (render_frame)` to keep menu opening responsive. |
| **Live toggle `1 -> 2` and `2 -> 1` mid-stream (incl. Refresh Rate -> Auto)** | Toggle happens inside `draw_gui()` (`render()` `L1528`), before `late_latch_end_frame()` (`L1640`). On `1 -> 2`: `late_latch_end_frame()` calls `sync_fps_divider()`, immediately resets `late_latch` and `compact_late_latch_sleep`, and returns. On `2 -> 1`: `sync_fps_divider()` resets `late_latch` (`timing == false`, `work_count = 0`, `frames_total = 0`, `extra_safety = 2000us`), `if (not late_latch.timing) return;` skips recording the transition frame, and full-rate `late_latch` starts a clean warmup from the next frame with zero stale samples or eroded margin. |
| **Suspend / resume (`on_unfocused` -> `on_focused`) & shutdown** | `on_focused()` resets `late_latch`, `compact_late_latch_sleep`, `last_display_time`, and `last_should_render`, and syncs `active_fps_divider`. If `frame_state.shouldRender == false` or `state_ == state::shutdown` follows a discarded frame, `L1059` executes `session.begin_frame()` (discarding the prior frame via `XR_FRAME_DISCARDED`) followed by `session.end_frame(predictedDisplayTime, {})`. |

### 3.4 Decision on Stage 0 Step 2 (Half-FPS Phase-Aligned `late_latch`)

**Recommendation: DEFER Step 2 until after Stage 1 (`XR_FB_space_warp`) hardware validation on Quest 3.**

Reasons:
1. **Different runtime pacing regimes**: In Stage 0 (without `XR_FB_space_warp`), Quest 3's `xrWaitFrame()` still returns every `1 * period` and relies on `XR_FRAME_DISCARDED` on alternating vsyncs. Once Stage 1 submits `XrCompositionLayerSpaceWarpInfoFB`, HorizonOS may throttle `xrWaitFrame()` directly to `2 * period` (or change `predictedDisplayPeriod`) and alters its compositor deadline to run AppSW optical-flow/warping synthesis.
2. **Unmeasured AppSW compositor margin**: `late_latch_compositor_margin_us = 9000` is tuned for rotational ATW only. The safe `spacewarp_compositor_margin_us` value must be measured empirically on Quest 3 with real AppSW active before re-enabling pre-`xrWaitFrame` sleeping.
3. **Clean debugging baseline**: Keeping `late_latch` bypassed during Stage 0 and Stage 1 guarantees that any pacing or visual artifact seen during Stage 1 MV sign calibration comes purely from `XR_FB_space_warp`, not from a tight late-latch sleep colliding with Phase Sync.
4. **File scope**: Adding `spacewarp_compositor_margin_us` to `hmd_traits` (`debug.wivrn.spacewarp_compositor_margin_us`) belongs in a post-Stage-1 tuning step alongside `hmd_traits.{h,cpp}` changes.

---

## 4. Build Verification Results

All builds executed with `WIVRN_WERROR=ON` (`-Wall -Wextra -pedantic -Wundef -Werror`) and **zero errors / zero warnings in `client/scenes/stream.{h,cpp}`**:

| Target | Exact Command | Result | Output Artifact |
|---|---|---|---|
| Desktop Linux Client (Debug, GCC, host Vulkan 1.4.370 / OpenXR 1.1.60) | `cmake --build build-client` | **PASS** (exit `0`, `[120/121]`) | `build-client/bin/wivrn` |
| Android `arm64-v8a` Native (Debug, NDK 29.0.14206865 Clang, `__ANDROID__`, Vulkan 1.3.268 / OpenXR 1.1.59) | `/home/yuzu/Android/Sdk/cmake/3.31.5/bin/ninja -C .cxx/Debug/176o5b2l/arm64-v8a` | **PASS** (exit `0`, `[66/66]`) | `build/intermediates/cxx/Debug/176o5b2l/obj/arm64-v8a/libwivrn.so` |
| Android `arm64-v8a` Native (RelWithDebInfo / `-DNDEBUG`, NDK 29 Clang) | `/home/yuzu/Android/Sdk/cmake/3.31.5/bin/ninja -C .cxx/RelWithDebInfo/4u1im2a3/arm64-v8a` | **PASS** (exit `0`, `[15/15]`) | `build/intermediates/cxx/RelWithDebInfo/4u1im2a3/obj/arm64-v8a/libwivrn.so` |
| Android APK Packaging (Gradle wrapper check) | `./gradlew --offline --version` | **SKIPPED IN SANDBOX** (`~/.gradle` read-only: `gradle-8.13-bin.zip.lck (只读文件系统)`) | Run `./gradlew assembleDebug --offline` from host shell to produce `build/outputs/apk/debug/WiVRn-debug.apk` |

---

## 5. Quest 3 On-Device Verification Checklist (Stage 0)

### 5.1 Build & Install APK (Host Shell)
```bash
./gradlew assembleDebug --offline
adb install -r build/outputs/apk/debug/WiVRn-debug.apk
```

### 5.2 Logcat Capture Commands
```bash
# Clear logcat before connecting
adb logcat -c

# Monitor Stage 0 mode transitions, late_latch silence, pipeline cadence, and errors
adb logcat -v time | grep -E "WiVRn|Half-rate|Full-rate|late latch|pipeline|Stream FOV mode|Recreating swapchain|XR_ERROR"
```

### 5.3 Test Matrix & Expected Pass Criteria

1. **Test 1 — Baseline Zero-Regression (`fps_divider == 1`, e.g. 90 Hz)**
   - Set Refresh Rate = `90`, Application SpaceWarp = **OFF**.
   - **Expect**:
     - No `"Half-rate mode enabled"` log line.
     - `late latch: sleep ...ms, work p99 ...ms, ..., repeated ~0%, skipped ~0% (rejected 0), extra safety ...us` logs every ~2.0 s (180 frames @ 90 Hz).
     - `pipeline (avg/max ms): ...` logs every ~2.0 s.
     - OVR Metrics Tool shows App FPS = `90`, Display Refresh = `90 Hz`, latency unchanged from before Stage 0.

2. **Test 2 — Half-FPS Startup (`fps_divider == 2`, 90 Hz -> 45 fps, or 120 Hz -> 60 fps)**
   - In Lobby Settings -> Video: Set Refresh Rate = `90`, Application SpaceWarp = **ON**, then connect.
   - **Expect**:
     - Logcat prints once: `Half-rate mode enabled (fps_divider=2): disabling late_frame_selection and late_latch`.
     - **Zero** `late latch:` log lines and **zero** `safety margin increased to 8000us` messages.
     - `pipeline (avg/max ms): ...` logs every **~4.0 s** at 90 Hz (180 rendered frames / 45 fps) or **~3.0 s** at 120 Hz (180 / 60 fps).
     - OVR Metrics Tool shows **App FPS ≈ 45** (at 90 Hz) or **60** (at 120 Hz), GPU utilization drops noticeably (defoveate work halved).
     - **Zero** flickering/glitches (verifying no unrendered acquired swapchain images).
     - Smooth ATW head rotation on intermediate vsyncs.

3. **Test 3 — Live In-Stream Toggle (`1 -> 2 -> 1`) & GUI Responsiveness**
   - Connect at 90 Hz (`fps_divider == 1`), wait >10 s so `late_latch` is active.
   - Open in-stream GUI (left thumbstick click) -> Settings -> Video -> toggle Application SpaceWarp **ON**.
   - Close GUI and observe 15 s:
     - **Expect**: `Half-rate mode enabled (fps_divider=2)` logged immediately; `late latch:` stops; OVR Metrics App FPS drops from `90` to `45`; compact stats show `Late latch sleep: 0.0 ms`, `Repeated frames: 0.0 %`.
   - Re-open GUI:
     - **Expect**: While GUI is open, laser pointer & scrolling run smoothly at full 90 Hz (`is_gui_interactable() == true`).
   - Toggle Application SpaceWarp **OFF** (or switch Refresh Rate to `Auto`), close GUI, observe 15 s:
     - **Expect**: `Full-rate mode restored (fps_divider=1)` logged; `late_latch` restarts cleanly from `extra_safety = 2000us` with fresh warmup (no immediate rejected-frame burst); OVR Metrics App FPS returns to `90`.

4. **Test 4 — Cropped FOV & Focus Suspend/Resume (`fps_divider == 2`)**
   - With `fps_divider == 2`, trigger Quest universal menu / brief headset sleep (>5 s) and return to WiVRn; if eye-tracked foveation / cropped FOV is active, verify no swapchain error or crash on resume (`Stream FOV mode` remains consistent, no `XR_ERROR_*`).
