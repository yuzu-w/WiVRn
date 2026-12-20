# WiVRn Application SpaceWarp — Master Progress & Recovery Checkpoint

> **Master plan:** [PLAN-spacewarp.md](../PLAN-spacewarp.md)
> **Maintainer:** `qa-verifier`
> **Last updated:** `2026-12-19 20:10 +0900` (VRChat Test #2 live telemetry captured; debugging all-4095 SHM depth — see [10-vrchat-depth-debug-handoff.md](10-vrchat-depth-debug-handoff.md))
> **Base:** `main` @ `f3c19410`. Nothing is committed: all work is uncommitted in the working tree. The index holds only the pre-existing staged baseline in `client/scenes/stream.{cpp,h}` (47+/60−; `git diff --cached | sha256sum` = `c71ea229…54ab98`).
> **Protocol:** `wivrn::protocol_version = 0xb04c9192c73e9108` (revision 2). Server, dashboard and APK **must** all be built from this tree.

This file is a self-contained handoff. A new session can resume from it alone, using §4 as the checklist.

---

## 1. Goal

True half-framerate OpenXR Application SpaceWarp (`XR_FB_space_warp`) in WiVRn for Quest 3 (and PICO 4 / 4 Ultra). Two constraints:
- no regression in full-framerate (`fps_divider == 1`) low-latency tuning;
- no extra MediaCodec decoder instances.

| Stage | Scope |
|---|---|
| 0 | Make `fps_divider > 1` coexist with `late_frame_selection` / `late_latch` |
| 1 | Client `XR_FB_space_warp`: MV + depth swapchains, 3D camera-MV shader with constant depth and a live sign-calibration bitmask. No protocol change |
| 2 | Server captures native OpenXR depth (`XR_KHR_composition_layer_depth`), downsamples, quantizes and compresses it, then streams it as `spacewarp_data_shard`. The client decodes it and feeds real depth into the MV shader |
| 3 | DX11 PCVR games (VRChat): a DXVK fork publishes stereo depth through the `WVD1` SHM + `WVDP` UDP sidecar into the Stage 2 pipeline |
| 4 (optional) | Dynamic-object MV: native TAA/DLSS MV pass-through, or depth-guided residual optical flow |

---

## 2. Status matrix

| Stage | Software status | Build / test | On-device (Quest 3) | Doc |
|---|---|---|---|---|
| Env & docs | **DONE** | — | — | [ENV-and-build-guide.md](ENV-and-build-guide.md) |
| Stage 0 (half-FPS fixes) | **VERIFIED** | PASS, all trees | **DONE** (2026-12-19): `runtime_throttled` (`VSnc=2`) eliminates `DiscardFrame` (`Stale=0, Early=0, Tear=0`) | [00](00-stage0-half-fps.md), [08](08-pre-validation-fixes.md) §7 |
| Stage 1 design / impl | **VERIFIED** | PASS, all trees | **DONE** (2026-12-19): Quest 3 `420×440`, `R16G16B16A16Sfloat` + `D32Sfloat`, `ASW=120/90 Type=App VSnc=2`, default `spacewarp_mv_flip=2` (`+dx, -dy, +dz`) | [01](01-stage1-xr-spacewarp-design.md), [04](04-stage1-implementation.md), [08](08-pre-validation-fixes.md) §7 |
| Stage 2 design | **VERIFIED** | — | — | [02](02-stage2-server-protocol-design.md) |
| Stage 2 server capture + codec (Wave 2) | **VERIFIED** | PASS; `test_spacewarp_codec` | **DONE** (mock E2E, `2026-12-19`): `384×384 12b` `boxes` 5 shards / `ramp` 67 shards | [05](05-stage2-server-and-stage3-ipc-impl.md), [08](08-pre-validation-fixes.md) §8 |
| Stage 2 protocol + session wiring (Wave 3A) | **VERIFIED** (Wave 3C) | PASS; `test_spacewarp_sharding` | **DONE** (mock E2E, `2026-12-19`): `dup=0 invalid=0 stale=0 evicted=0` | [06](06-stage2-protocol-and-server-wiring.md), [08](08-pre-validation-fixes.md) §8 |
| Stage 2 client real depth (Wave 3B) | **VERIFIED** (Wave 3C + `-O3` fix) | PASS; `test_spacewarp_depth_receiver` (+ `avg_decode_us`) | **DONE** (mock E2E, `2026-12-19`): `boxes` 601/601 real (`2.91 ms`), `ramp` 300/300 real (`4.96 ms`), `queue_drop=0`, `ASW=120` | [07](07-stage2-client-real-depth.md), [08](08-pre-validation-fixes.md) §8 |
| Stage 3 server IPC + mock producer | **VERIFIED** (Pre-Val + vectorized mock) | PASS; `test_external_depth` (+ UDP/SHM bounded wait, ASan/UBSan) | **DONE** (`2026-12-19`): `SHM WVD1 + UDP WVDP` live at 65 fps, clean 200 ms timeout fallback | [03](03-stage3-dxvk-ipc-design.md), [05](05-stage2-server-and-stage3-ipc-impl.md), [08](08-pre-validation-fixes.md) §8 |
| Stage 3 DXVK producer patch | **VERIFIED** (Pre-Val + `pre_clear` + `.status`, 2026-12-19) in `/home/yuzu/项目/vrchat-dfr-linux`, patches `0003`/`0004`, uncommitted | PASS: 8/8 Wine + VRS + Vulkan Validation E2E (`0 B` `validation.log`), installed in `proton-ge-11-14-rtsp-se4-p13` (`GE-Proton11-14` DXVK `c83b028+`) | **DONE** (`2026-12-19 20:39`): real VRChat depth after the draw-clear fix (`via=pre_clear`, `real=450/10 s`, upright, eyes correct); close-range black fixed by client `spacewarp_min_depth_m=0.1` | [03](03-stage3-dxvk-ipc-design.md) §6.5, [09](09-dxvk-fix-and-e2e-report.md), [10](10-vrchat-depth-debug-handoff.md), vrchat-dfr-linux `docs/wivrn-depth-export.md` |
| Stage 4 | 4b (residual optical flow, FFX full-res): **4b.1 DONE** (`2026-12-20`, offline PASS + VRChat on-device check); **4b.2 residual + protocol + headset overlay implemented, offline PASS** (`test_flow_residual`, `test_residual_flow`), on-device check pending; 4b.3+ not started | — | — | [PLAN](../PLAN-spacewarp.md) Stage 4, [11](11-stage4b-residual-optical-flow-design.md) |

Pre-validation audit result (2026-12-19): **PASS (0 defects)**. Three pre-validation fixes landed and were independently audited across both repositories before on-device testing:
1. Eliminated 1-frame external-depth lag by deferring `external_depth` acquisition in `compositor::layer_commit()` until after `vk.device.waitSemaphores(*sem)` with condvar-assisted `wait_and_try_acquire_frame()` (0 µs added to video encoders, 0 µs wait when no producer exists).
2. Raised client OpenXR depth swapchain `min_out_near` to `0.02 m` (`D32F`/`D24`) / `0.05 m` (`D16`) for 4×–10× better Standard-Z far precision without altering `enc_near_z` (`0.001 m` decode).
3. Guarded DXVK's 100 ms timeout slot reuse in `DxvkWivrnDepth::beginCapture()` with `isInUse(DxvkAccess::Write)` and verified all 4 Wine E2E cases under `--with-vrs --validate` with 0 Vulkan validation errors. See [08](08-pre-validation-fixes.md), [09](09-dxvk-fix-and-e2e-report.md), and [99-verification-log.md](99-verification-log.md).

---

## 3. File inventory (all uncommitted)

### 3.1 New files
| File | Stage | Purpose |
|---|---|---|
| `client/scenes/stream_spacewarp.{h,cpp}` | 1, 2 | `XR_FB_space_warp` swapchains, render pass, const-depth and real-depth pipelines, depth upload slots, `select_depth()`, `record()` |
| `client/scenes/spacewarp_depth_receiver.{h,cpp}` | 2 | Non-blocking shard reassembly, `depth_decoder` thread, frame pool, decoded ring and `lookup()` |
| `client/shaders/spacewarp.glsl` | 1 | Fullscreen-triangle vertex shader and constant-depth MV fragment shader (128 B push constants) |
| `client/shaders/spacewarp_depth.frag.glsl` | 2 | Real-depth fragment shader (`usampler2DArray`, R16_UINT, log/standard decode, `gl_FragDepth`) |
| `common/spacewarp_codec.{h,cpp}` | 2 | Quantization, clip-plane normalization, `zlib_med_bs` (MED + zigzag + byte-plane + raw deflate), optional LZ4 |
| `server/compositor/depth_capture.{h,cpp}` | 2, 3 | GPU downsample + readback slots and `depth_sender` thread (encode → sink); CPU and discontinuity submits |
| `server/compositor/shaders/depth_downsample.comp` | 2 | Min-depth (or nearest) downsample and quantization; flip/reversed-Z handling |
| `server/driver/external_depth.{h,cpp}` | 3 | `WVD1` SHM seqlock reader and `WVDP` UDP notify listener |
| `server/driver/spacewarp_sharding.h` | 2 | `spacewarp_clamp_dims`, `spacewarp_shard_count`, `spacewarp_emit_shards` (header only) |
| `tools/mock_external_depth.py` | 3 | Zero-dependency mock producer (`boxes`/`ramp`/`flat`/`pulse`) |
| `tests/test_spacewarp_codec.cpp`, `tests/test_external_depth.cpp`, `tests/test_spacewarp_sharding.cpp`, `tests/test_spacewarp_depth_receiver.cpp` | 2, 3 | Standalone unit/integration tests (§5.3) |
| `docs/spacewarp/*`, `docs/PLAN-spacewarp.md` | — | Design, implementation and verification docs |

### 3.2 Modified files
| File | Stage | Change |
|---|---|---|
| `client/scenes/stream.{h,cpp}` | 0, 1, 2 | Contains the staged baseline plus unstaged changes: `sync_fps_divider()` and the late-latch/late-selection gating (Stage 0); `ensure_spacewarp()`, the submit path and `next` chain (Stage 1); `info.space_warp`, `depth_receiver`, the shard handler, `lookup()`/`select_depth()` and 10 s depth stats (Stage 2) |
| `client/application.cpp`, `client/xr/system.{h,cpp}`, `client/scene.{h,cpp}`, `client/utils/env.h`, `client/hmd_traits.h` | 1 | Extension enablement, space-warp properties, swapchain helpers, debug properties, `spacewarp_*` traits |
| `common/wivrn_packets.h` | 2 | `headset_info_packet::space_warp`; `to_headset::spacewarp_data_shard` (appended last to the variant) |
| `common/CMakeLists.txt` | 2 | `spacewarp_codec.cpp`, `ZLIB::ZLIB`, optional `external/lz4` |
| `server/CMakeLists.txt` | 2, 3 | `XRT_FEATURE_OPENXR_LAYER_DEPTH ON`, new sources |
| `server/compositor/compositor.{h,cpp}` | 2, 3 | Depth extraction from `XRT_LAYER_PROJECTION_DEPTH`, depth source priority, dual-semaphore wait, `configure_/disable_spacewarp_depth()` |
| `server/driver/configuration.{h,cpp}` | 3 | `external-depth` config block |
| `server/driver/wivrn_session.{h,cpp}` | 2 | `update_spacewarp_depth()`, `send_spacewarp_depth()` sink, pause/teardown, reconnect validation |

---

## 4. Quick resume checklist (new session)

1. Check the tree. **Never** discard or restage anything: the staged `stream.{h,cpp}` baseline must stay byte-identical.
   ```bash
   git status -s && git diff --stat && git diff --cached --stat
   git diff --cached | sha256sum   # expect c71ea2291b829463dd076d1f9ba6923274b7af651c5e9f50311720d97154ab98
   ```
2. Read [10-vrchat-depth-debug-handoff.md](10-vrchat-depth-debug-handoff.md) first for the active VRChat all-4095 depth debug state, then the last entry of [99-verification-log.md](99-verification-log.md).
3. Rebuild and re-test with §5 if anything changed.
4. Continue with §6 (on-device) or §7 (next development).
5. Rules (`AGENTS.md`): no pull requests and no issue interaction. Commit only when the user asks.

---

## 5. Build, test & ready-to-test artifacts (verified 2026-12-19, Pre-Validation Audit)

### 5.0 Final ready-to-test binary paths
| Component | Absolute path | Size | Mtime (`+0900`) | SHA-256 (prefix) |
|---|---|---:|---|---|
| WiVRn Server (primary) | `/home/yuzu/Android/WiVRn/build-server/server/wivrn-server` | 161,552,632 B | `2026-12-19 18:35:40` | exports `wait_and_try_acquire_frame` |
| WiVRn Dashboard Server | `/home/yuzu/Android/WiVRn/build-dashboard/server/wivrn-server` | 196,714,456 B | `2026-12-19 18:36:08` | exports `wait_and_try_acquire_frame` |
| Quest 3 Client APK | `/home/yuzu/Android/WiVRn/build/outputs/apk/debug/WiVRn-debug.apk` | 63,880,021 B | `2026-12-19 19:28:32` | `c98b291d…cacebd8` (`mv_flip=2` + `VSnc=2` fix + `-O3` codec + `avg_decode_us`, deployed on Quest 3) |
| DXVK `d3d11.dll` (`GE-Proton11-14`, Gaze VRS + WiVRn depth + pre-clear capture) | `/home/yuzu/项目/vrchat-dfr-linux/dist/dxvk-v3.1.1-235-gf90f1bf1-GE-Proton11-14/d3d11.dll` | 23,983,356 B | `2026-12-19 19:53:49` | `2ceebb99…8ae8b1f` (installed in `proton-ge-11-14-rtsp-se4-p13`) |
| DXVK `dxgi.dll` (`GE-Proton11-14`) | `/home/yuzu/项目/vrchat-dfr-linux/dist/dxvk-v3.1.1-235-gf90f1bf1-GE-Proton11-14/dxgi.dll` | 19,980,736 B | `2026-12-19 19:53:49` | `f3502cc5…6c052dc3` (installed in `proton-ge-11-14-rtsp-se4-p13`) |

### 5.1 Native trees
| Tree | `WIVRN_WERROR` | Command | Result |
|---|---|---|---|
| Server | ON | `cmake --build build-server` | PASS. Only the existing Monado `solarxr_device.c:266` LTO warning |
| Linux client | ON | `cmake --build build-client` | PASS, 0 warnings |
| Dashboard | OFF (cache) | `cmake --build build-dashboard` | PASS, 0 WiVRn warnings |
| Android Debug | ON | `/home/yuzu/Android/Sdk/cmake/3.31.5/bin/ninja -C .cxx/Debug/176o5b2l/arm64-v8a` | PASS |
| Android RelWithDebInfo | ON | `/home/yuzu/Android/Sdk/cmake/3.31.5/bin/ninja -C .cxx/RelWithDebInfo/4u1im2a3/arm64-v8a` | PASS |

### 5.2 APK
```bash
env ANDROID_HOME=$HOME/Android/Sdk JAVA_HOME=$HOME/.jdks/jbr-21.0.11 ./gradlew assembleDebug --offline
```
- Result: **BUILD SUCCESSFUL** (18 s incremental, fully offline).
- Output: `build/outputs/apk/debug/WiVRn-debug.apk`, 63,880,021 B, mtime `2026-12-19 19:28:32 +0900`, sha256 `c98b291dc3a2af8b5717ec1b64319b58a1594fdbb191990aa482c7c4dcacebd8`. `common/spacewarp_codec.cpp` compiles with `-O3` (verified in `.cxx/Debug/1l3c301h/arm64-v8a/build.ninja`), and `lib/arm64-v8a/libwivrn.so` embeds `spacewarp.vert`, `spacewarp.frag`, `spacewarp_depth.frag`, `min_out_near` (`0.02f` / `0.05f`), default `spacewarp_mv_flip = 2`, the `VSnc=2` `runtime_throttled` pacing fix, and `avg_decode_us` telemetry.
- Use JBR 21: Gradle 8.13 fails on the system JDK 25.
- The shell is fish. Use `env A=x B=y cmd`, not `export A=x B=y`.

### 5.3 Tests (run from the repo root; each prints `ALL … PASSED`)
```bash
# codec
g++ -std=c++23 -O2 -Wall -Wextra -Wpedantic -Wundef -Werror -Icommon \
  tests/test_spacewarp_codec.cpp common/spacewarp_codec.cpp -lz -o /tmp/t_codec && /tmp/t_codec

# Stage 3 IPC (spawns tools/mock_external_depth.py)
g++ -std=c++23 -O2 -Wall -Wextra -Wpedantic -Werror -Iserver -Icommon \
  -isystem build-server/_deps/monado-src/src/xrt/include \
  -isystem build-server/_deps/monado-src/src/xrt/auxiliary \
  -isystem build-server/_deps/monado-build/src/xrt/include \
  tests/test_external_depth.cpp server/driver/external_depth.cpp common/spacewarp_codec.cpp \
  build-server/_deps/monado-build/src/xrt/auxiliary/os/libaux_os.a \
  build-server/_deps/monado-build/src/xrt/auxiliary/util/libaux_util.a \
  -lz -lpthread -o /tmp/t_extdepth && /tmp/t_extdepth

# protocol + sharding (prints protocol_version)
g++ -std=c++23 -O2 -Wall -Wextra -Wpedantic -Wundef -Werror \
  -Wno-missing-field-initializers -Wno-unused-parameter -Wno-sign-compare \
  -Icommon -Iserver/driver -isystem external \
  tests/test_spacewarp_sharding.cpp common/smp.cpp common/crypto.cpp -lcrypto \
  -o /tmp/t_shard && /tmp/t_shard

# client receiver
g++ -std=c++23 -O2 -Wall -Wextra -Wpedantic -Wundef -Werror \
  -Wno-missing-field-initializers -Wno-unused-parameter -Wno-sign-compare \
  -Icommon -Iclient/scenes -Iserver/driver -isystem external \
  tests/test_spacewarp_depth_receiver.cpp client/scenes/spacewarp_depth_receiver.cpp \
  common/spacewarp_codec.cpp common/smp.cpp common/crypto.cpp \
  -lz -lcrypto -lspdlog -lfmt -pthread -o /tmp/t_rx && /tmp/t_rx
```
Expected stderr from the receiver test:
- `failed to decode frame 1002` (the corrupt-payload case);
- `frame index jumped back from 5000 to 1` (the reset case).

Codec reference numbers (384×384 per eye, 12 bit, `zlib_med_bs`):

| Scene | Compressed | Ratio | Shards | Bitrate | Encode / decode |
|---|---|---|---|---|---|
| room | 11.8 KB | 50× | 9 | 4.2 Mbps @45 fps | 0.37 / 0.38 ms |
| VR crowd | 49.9 KB | 11.8× | 37 | 18 Mbps @45 fps | — |
| noise worst case | 224 KB | — | 165 | 81 Mbps | — |

---

## 6. On-device Quest 3 runbook

### 6.0 Install (all stages)
```bash
# Build: §5.1 + §5.2. Rebuild build-server too (the protocol changed).
adb connect 192.168.1.48:5555
adb -s 192.168.1.48:5555 install -r build/outputs/apk/debug/WiVRn-debug.apk
adb logcat -c
```
- Server: env vars such as `WIVRN_FORCE_DEPTH_CAPTURE` only reach a server started by hand, e.g. `env WIVRN_FORCE_DEPTH_CAPTURE=1 build-server/server/wivrn-server`. The server the dashboard autostarts does not see them.
- Stop the dashboard-spawned server first: `pkill -KILL wivrn-server`. Do not run two servers.

### 6.1 Stage 0: half-FPS (details: [00 §5](00-stage0-half-fps.md))
```bash
adb logcat -v time | grep -E "WiVRn|Half-rate|Full-rate|late latch|pipeline|XR_ERROR"
```
1. With `fps_divider = 1` at 90 Hz: `late latch:` logs every ~2 s. There is no `Half-rate` line.
2. With Application SpaceWarp ON (`fps_divider = 2`):
   - `Half-rate mode enabled (fps_divider=2)` is logged once;
   - **no** `late latch:` lines;
   - `pipeline` logs every ~4 s;
   - OVR Metrics shows App FPS ≈ 45.
3. Toggle live 1 → 2 → 1 from the in-stream GUI: you should see `Full-rate mode restored` and late latch recovering.

### 6.2 Stage 1: constant-depth AppSW + MV sign calibration (details: [04 §5](04-stage1-implementation.md))
1. Startup log: `SpaceWarp (XR_FB_space_warp) support: true (recommended WxH)` and `Advertising XR_FB_space_warp to the server: WxH`.
2. Stream at `fps_divider = 2`: `Initialized XR_FB_space_warp: …`. OVR Metrics should show **AppSW Active**.
3. Calibration, live via `adb shell setprop debug.wivrn.<prop>`. Start from these values:
   - `spacewarp_mv_flip 0`
   - `spacewarp_const_depth_m 2.0`
   - `spacewarp_debug_force_skip false`
4. Check that AppSW is live:
   - `spacewarp_debug_force_skip true` should bring back 45 Hz judder;
   - `spacewarp_mv_flip 32` (zero MV) should bring back ATW judder.
5. If strafing doubles the judder, try `mv_flip` values `1` / `2` / `4` / `7` / `8` / `16`. **Record the winning value** in PLAN §6.2.
6. To force Stage 1 even while real depth arrives: `spacewarp_force_const_depth 1`.

### 6.3 Stage 2/3: real depth (details: [07 §7](07-stage2-client-real-depth.md))
```bash
adb logcat -s WiVRn:I | grep -iE "space_warp|spacewarp|SpaceWarp depth"
```
1. Stream with `fps_divider = 2`. The client should log `XR_FB_space_warp real-depth pipeline ready (R16_UINT 2-layer, …)`.
2. The server should log `SpaceWarp: depth streaming enabled, headset recommends WxH, requesting …` and `SpaceWarp depth_capture initialized: …`.
3. **Native depth:** run an OpenXR app that submits `XR_KHR_composition_layer_depth`. Every 10 s the client logs `SpaceWarp depth: real=N …`:
   - `real` should be close to the rendered frame count;
   - `missing` and `invalid` should be about 0;
   - `allocated real-depth upload slot …` should appear once per slot.
4. **Mock external depth (Stage 3 path, no game needed).** Enable the receiver in `~/.config/wivrn/config.json`. `WIVRN_FORCE_DEPTH_CAPTURE=1` alone does **not** create it:
   ```json
   "external-depth": { "enabled": true }
   ```
   Optional keys: `"shm-path"` (default `/dev/shm/wivrn_ext_depth`), `"udp-port"` (default 9022), `"max-frame-age-ms"`, `"timeout-ms"`.

   Restart the server, connect with `fps_divider = 2` and a scene that does not submit depth, then run:
   ```bash
   python3 tools/mock_external_depth.py --pattern boxes --fps 45
   ```
   - Strafe: the 1.2 m box should shift more than the 3 m frame and the 10 m wall.
   - Stopping the mock gives a few `marker`/`missing` frames (`FRAME_SKIP`), then `idle` after 500 ms.
   - `--pattern flat` should look identical to `spacewarp_force_const_depth 1` at `const_depth_m 2.0`.
   - `--drop-every 30` exercises the discontinuity markers.
5. **Priority:** a native-depth app combined with the mock should use native depth. External depth is ignored until the native app closes.
6. **A/B:** compare `spacewarp_force_const_depth 1` with `0`. Near/far parallax should be clearly more stable with real depth.
7. **Robustness:** no `frame render failed` and no `real-depth upload failed`. Video must never stall under Wi-Fi stress; only `missing` rises.
8. **Lifecycle:** GUI open/close, recenter, `fps_divider` 2→1→2 live, pause > 3 s, reconnect. Expect no crash and no black frame.
9. **Validation:** run once with `./gradlew assembleDebugWithValidationLayer --offline` and real depth active. Expect zero `VUID-*` errors.
10. **Orientation:** if depth looks vertically mirrored (MV/depth misaligned on vertical motion near silhouettes), fix it on the **server** (`depth_downsample.comp` flip handling). Do not fix it on the client.
11. Record bandwidth, timings and artifacts in PLAN §6.3. Reset the debug properties at the end.

Server debugging knobs:

| Variable | Effect |
|---|---|
| `WIVRN_FORCE_DEPTH_CAPTURE=1` | Capture even at `fps_divider = 1` |
| `WIVRN_SPACEWARP_MAX_DEPTH_DIM` | Per-eye cap, default 384 |
| `WIVRN_SPACEWARP_DEPTH_PRECISION` | 10–16 |
| `WIVRN_SPACEWARP_DEPTH_FORMAT=standard` | Standard-Z instead of log depth |
| `WIVRN_SPACEWARP_DEPTH_COMPRESSION=none\|zlib\|lz4` | Compression backend |
| `WIVRN_SPACEWARP_DEPTH_FILTER=nearest` | Nearest instead of min-depth downsampling |
| `WIVRN_SPACEWARP_LOG_DEPTH=1` | Debug log sink, forced mode without a headset |
| `WIVRN_DEPTH_SHM_PATH` | SHM path override |

### 6.4 Stage 3: Quest 3 + VRChat End-to-End Verification Runbook (details: [09](09-dxvk-fix-and-e2e-report.md))

Run §6.1 → §6.2 (lock `spacewarp_mv_flip`) → §6.3 step 4 (mock producer) first so WiVRn client/server are proven before launching VRChat.

1. **Install the newly built Quest 3 APK:**
   ```bash
   adb connect 192.168.1.48:5555
   adb -s 192.168.1.48:5555 install -r /home/yuzu/Android/WiVRn/build/outputs/apk/debug/WiVRn-debug.apk
   adb -s 192.168.1.48:5555 logcat -c
   ```
2. **Install the newly built DXVK DLLs into VRChat's Proton (`proton-ge-11-14-rtsp-se4-p13`)** *(close VRChat first)*:
   ```bash
   python3 /home/yuzu/项目/vrchat-dfr-linux/scripts/proton.py install --in-place \
     --dxvk-from /home/yuzu/项目/vrchat-dfr-linux/dist/dxvk-v3.1.1-235-gf90f1bf1-GE-Proton11-14 \
     proton-ge-11-14-rtsp-se4-p13
   python3 /home/yuzu/项目/vrchat-dfr-linux/scripts/proton.py doctor
   ```
   - Expected `proton.py doctor` line: `ok app 438100 uses 'proton-ge-11-14-rtsp-se4-p13' with gaze DXVK v3.1.1-235-gf90f1bf1-GE-Proton11-14-dfr.c83b028+`.
3. **Enable `external-depth` in `~/.config/wivrn/config.json`:**
   ```json
   "external-depth": { "enabled": true }
   ```
4. **Stop any existing server and launch the newly built WiVRn server:**
   ```bash
   pkill -KILL wivrn-server
   /home/yuzu/Android/WiVRn/build-server/server/wivrn-server
   ```
5. **Set VRChat (`app 438100`) Steam Launch Options** (enables both Gaze VRS and WiVRn Depth Export with 5 s diagnostic logs):
   ```text
   OXR_VIEWPORT_SCALE_PERCENTAGE=50 PROTON_DXVK_LEGACY=0 DXVK_GAZE_VRS=1 DXVK_GAZE_CONFIG=/home/yuzu/.config/vrchat-dfr/dfr.conf DXVK_WIVRN_DEPTH=1 DXVK_WIVRN_DEPTH_LOG=1 WINEDLLOVERRIDES="iyuv_32=" DRI_PRIME=1 PROTON_USE_WAYLAND=1 PROTON_USE_XALIA=0 mangohud %command%
   ```
6. **Connect Quest 3 & configure in-headset / in-game settings:**
   - In WiVRn on Quest 3: set a fixed refresh rate (e.g. 90 Hz) and turn **Application SpaceWarp ON** (`fps_divider = 2`).
   - In VRChat Graphics Settings: enable **Force Near Clip Plane to 1 mm** (matches default `DXVK_WIVRN_DEPTH_NEAR=0.001`).
7. **Watch live logs & verify end-to-end real depth + AppSW:**
   ```bash
   adb -s 192.168.1.48:5555 logcat -s WiVRn:I | grep -iE "space_warp|spacewarp|SpaceWarp depth"
   ```
   - Server terminal: expect `External depth receiver active: shm=/dev/shm/wivrn_ext_depth ...`, then `External depth: receiving frames (...x..., 12-bit) from producer` once VRChat renders.
   - Quest 3 logcat: expect `XR_FB_space_warp real-depth pipeline ready`, and every 10 s `SpaceWarp depth: real=N ...` with `missing ≈ 0` and `invalid = 0`.
   - DXVK log (`VRChat_d3d11.log`): expect `WivrnDepth: first depth frame published to WiVRn` alongside `GazeVRS: promoted stereo pass ...` and ~1:1 frame publish cadence with `dropped=0`.
   - Visual checks in VRChat:
     - Strafe side-to-side near a foreground avatar/object with a distant background: near/far parallax should stay locked cleanly compared to `adb shell setprop debug.wivrn.spacewarp_force_const_depth 1`.
     - If vertical silhouettes warp inversely on vertical head bob, set `DXVK_WIVRN_DEPTH_FLIP_Y=1` (or `0`) in Steam launch options; if left/right eyes appear swapped, set `DXVK_WIVRN_DEPTH_SWAP_EYES=1`.
     - Remove `DXVK_WIVRN_DEPTH_LOG=1` once verified.

---

## 7. Next steps

1. **On-device Quest 3 + VRChat testing** (§6.1 → §6.2 → §6.3 → §6.4). Lock the `spacewarp_mv_flip` default (and `DXVK_WIVRN_DEPTH_FLIP_Y` / eye order if needed) after live calibration. Record results in PLAN §6.
2. **Possible Stage 2/3 refinements** (only after on-device data):
   - automatic DXVK clip-plane detection (currently using `DXVK_WIVRN_DEPTH_NEAR=0.001` matching VRChat's 1 mm near-clip setting);
   - shrinking the client frame-id stale window on server restart;
   - LZ4 if zlib decode time on Quest 3 is significant (needs `external/lz4`).
3. **Stage 4 (deferred):** dynamic-object MV, either native TAA/DLSS MV pass-through or depth-guided residual optical flow. Re-evaluate after Stage 3 on-device results.
4. **Packaging:** commit (when the user asks), then rebuild server, dashboard and APK together through `build-pkg/PKGBUILD`.
