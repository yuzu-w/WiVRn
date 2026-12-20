# DXVK WiVRn Depth Export — Slot-Reuse Fix, Rebuild & E2E Validation Report

> **Author:** `dxvk-fix-build`
> **Date:** `2026-12-19`
> **DXVK Patch Repository:** `/home/yuzu/项目/vrchat-dfr-linux` (`main` @ `c83b028`, uncommitted working tree)
> **DXVK Submodule:** `/home/yuzu/项目/vrchat-dfr-linux/dxvk` (detached at pinned `0cfe0898`, clean)
> **Built DLL Version:** `v3.1.1-235-gf90f1bf1-GE-Proton11-14-dfr.c83b028+`

---

## 1. Summary

1. **Fixed Problem #3 (100 ms timeout GPU-in-flight readback slot reuse guard)** in `/home/yuzu/项目/vrchat-dfr-linux/patches/dxvk/0003-dxvk-Add-WiVRn-depth-export-sources.patch` (`src/dxvk/dxvk_wivrn_depth.cpp`, `DxvkWivrnDepth::beginCapture()`).
   - **Root cause:** In `DxvkWivrnDepth::runWorker()`, if a GPU command list stalls longer than 100 ms, the worker breaks out of its polling loop, increments `m_statDropped`, and clears `slot.busy = false` even though `slot.buffer->isInUse(DxvkAccess::Write)` is still `true`. Previously, `beginCapture()` checked only `!m_slots[i].busy.load(std::memory_order_acquire)`, allowing a new frame's compute dispatch to overwrite a `VkBuffer` while the prior GPU command list was still writing to it.
   - **Fix:** Added `&& (!m_slots[i].buffer || !m_slots[i].buffer->isInUse(DxvkAccess::Write))` to the slot-selection check in `DxvkWivrnDepth::beginCapture()`. A timed-out slot is skipped until the GPU retires its in-flight write, preventing GPU write-after-write hazards and host readback corruption; if all 3 slots are busy or still in flight, `m_statNoSlot` increments and the frame is safely skipped.
   - **Patch hygiene:** Regenerated `0003-dxvk-Add-WiVRn-depth-export-sources.patch` in an isolated temporary clone using the exact flags from `scripts/dxvk-patches.sh` (`git format-patch -q -k --no-signature --zero-commit --full-index`), preserving original author/date/message, updating diffstat (`705` → `707`, `1187` → `1189`) and full-index blob SHA-1, leaving patches `0001`, `0002`, `0004` and the `dxvk/` submodule untouched. Verified `scripts/dxvk-patches.sh check` → `ok 0cfe0898`.
2. **Rebuilt DXVK DLLs for the user's VRChat Proton variant (`GE-Proton11-14`, base commit `f90f1bf180f4`)**:
   - Built `d3d11.dll` and `dxgi.dll` with GE-Proton11-14's DXVK patches + `0001`–`0004` (16384 px Gaze VRS + WiVRn depth export + `isInUse` timeout guard) into `/home/yuzu/项目/vrchat-dfr-linux/dist/dxvk-v3.1.1-235-gf90f1bf1-GE-Proton11-14/`.
   - Compiled all 158 Ninja targets (`dxvk_wivrn_depth.h`, `dxvk_wivrn_depth_ms.h`, `dxvk_wivrn_depth.cpp.obj`, `dxvk_gaze_vrs.cpp.obj`, `dxvk_context.cpp.obj`, `d3d11_interop.cpp.obj`, `d3d11_context_imm.cpp.obj`, `d3d11_texture.cpp.obj`, `dxgi.dll`, `d3d11.dll`) cleanly with 0 errors and 0 warnings.
3. **Full Wine + Vulkan Validation Layer + Gaze VRS Co-existence E2E Suite (`--with-vrs --validate`)**:
   - **ALL 4/4 cases PASSED** on `AMD Radeon RX 7900 XTX (RADV NAVI31, radv 26.3.2)` with 1:1 depth-frame deduplication and UDP ping delivery, **0 Vulkan validation errors** (`validation.log` = `0 B` in all 4 cases), and Gaze VRS simultaneously active on the same RGBA16F scene pass.
4. **Read-Only Proton Readiness Check**:
   - Inspected Steam Proton setup via `scripts/proton.py list` and `scripts/proton.py doctor` without modifying the user's Steam/Proton files, and documented exact one-line install + launch commands below.

---

## 2. Exact Patch Diff & Repository Cleanliness

### 2.1 `git -C /home/yuzu/项目/vrchat-dfr-linux diff`

```diff
diff --git a/patches/dxvk/0003-dxvk-Add-WiVRn-depth-export-sources.patch b/patches/dxvk/0003-dxvk-Add-WiVRn-depth-export-sources.patch
index 24d989a..be48961 100644
--- a/patches/dxvk/0003-dxvk-Add-WiVRn-depth-export-sources.patch
+++ b/patches/dxvk/0003-dxvk-Add-WiVRn-depth-export-sources.patch
@@ -8,14 +8,14 @@ Downsample the stereo scene depth into WiVRn's log-encoded linear depth on the G
 
 Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>
 ---
- src/dxvk/dxvk_wivrn_depth.cpp             | 705 ++++++++++++++++++++++
+ src/dxvk/dxvk_wivrn_depth.cpp             | 707 ++++++++++++++++++++++
  src/dxvk/dxvk_wivrn_depth.h               | 219 +++++++
  src/dxvk/dxvk_wivrn_depth_shm.h           | 109 ++++
  src/dxvk/meson.build                      |   3 +
  src/dxvk/shaders/dxvk_wivrn_depth.comp    |   5 +
  src/dxvk/shaders/dxvk_wivrn_depth.glsl    | 140 +++++
  src/dxvk/shaders/dxvk_wivrn_depth_ms.comp |   6 +
- 7 files changed, 1187 insertions(+)
+ 7 files changed, 1189 insertions(+)
  create mode 100644 src/dxvk/dxvk_wivrn_depth.cpp
  create mode 100644 src/dxvk/dxvk_wivrn_depth.h
  create mode 100644 src/dxvk/dxvk_wivrn_depth_shm.h
@@ -25,10 +25,10 @@ Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>
 
 diff --git a/src/dxvk/dxvk_wivrn_depth.cpp b/src/dxvk/dxvk_wivrn_depth.cpp
 new file mode 100644
-index 0000000000000000000000000000000000000000..b333fc21598b467338dedfd810aeb7b50b883b9f
+index 0000000000000000000000000000000000000000..0a67955bb1336eb019fa4304a70edec1256738ff
 --- /dev/null
 +++ b/src/dxvk/dxvk_wivrn_depth.cpp
-@@ -0,0 +1,705 @@
+@@ -0,0 +1,707 @@
 +#include "dxvk_wivrn_depth.h"
 +
 +#include "dxvk_buffer.h"
@@ -279,11 +279,13 @@ index 0000000000000000000000000000000000000000..b333fc21598b467338dedfd810aeb7b5
 +      wivrn_depth::MinPrecision, wivrn_depth::MaxPrecision);
 +
 +    // Find a free readback slot. A slot stays busy until the worker
-+    // has published or dropped its contents.
++    // has published or dropped its contents, and after a timeout its
++    // buffer may still be in flight on the GPU.
 +    uint32_t slotIndex = SlotCount;
 +
 +    for (uint32_t i = 0u; i < SlotCount; i++) {
-+      if (!m_slots[i].busy.load(std::memory_order_acquire)) {
++      if (!m_slots[i].busy.load(std::memory_order_acquire)
++       && (!m_slots[i].buffer || !m_slots[i].buffer->isInUse(DxvkAccess::Write))) {
 +        slotIndex = i;
 +        break;
 +      }
```

### 2.2 Patch Apply Check & `git status`

```text
$ bash /home/yuzu/项目/vrchat-dfr-linux/scripts/dxvk-patches.sh check
ok        0cfe0898
```

- **`/home/yuzu/项目/vrchat-dfr-linux` (`git status`):**
  - Branch `main` (2 commits ahead of `origin/main`: `75b5225`, `c83b028`).
  - Only modified tracked file: `patches/dxvk/0003-dxvk-Add-WiVRn-depth-export-sources.patch` (uncommitted as instructed; `dist/` is gitignored).
- **`/home/yuzu/项目/vrchat-dfr-linux/dxvk` (`git status`):**
  - Detached `HEAD` at pinned commit `0cfe0898`, working tree completely clean (`无文件要提交，工作区干净`).

---

## 3. Built DXVK DLL Artifacts

### 3.1 Build Command & Toolchain

Host cross-compilation via `scripts/build-dxvk.sh --variant GE-Proton11-14` using host `x86_64-w64-mingw32-gcc` / `x86_64-w64-mingw32-g++` (GCC 16.2.0), `glslangValidator`, `ninja` 1.13.2, and Meson 1.12.1 (`/home/yuzu/.gemini/antigravity/brain/305bcd74-8026-4aa9-9a30-906edc3e9f7a/scratch/meson-venv/bin/meson`):

```bash
PATH=/home/yuzu/.gemini/antigravity/brain/305bcd74-8026-4aa9-9a30-906edc3e9f7a/scratch/meson-venv/bin:/usr/local/bin:/usr/bin:/bin \
  DXVK_BUILD_JOBS=16 \
  bash /home/yuzu/项目/vrchat-dfr-linux/scripts/build-dxvk.sh --variant GE-Proton11-14
```

Build result:
```text
Built DXVK v3.1.1-235-gf90f1bf1-GE-Proton11-14-dfr.c83b028+: /home/yuzu/项目/vrchat-dfr-linux/dist/dxvk-v3.1.1-235-gf90f1bf1-GE-Proton11-14/d3d11.dll /home/yuzu/项目/vrchat-dfr-linux/dist/dxvk-v3.1.1-235-gf90f1bf1-GE-Proton11-14/dxgi.dll
```

### 3.2 Artifact Paths, Sizes, Timestamps & Checksums

| File | Size (bytes) | Timestamp (`+0900`) | SHA-256 | Embedded Version |
|---|---:|---|---|---|
| `/home/yuzu/项目/vrchat-dfr-linux/dist/dxvk-v3.1.1-235-gf90f1bf1-GE-Proton11-14/d3d11.dll` | `23,956,504` | `2026-12-19 18:41:24.765` | `5813828bef42a4712f3219401853b12b1e148ba966765138b4ccd848be7007e9` | `v3.1.1-235-gf90f1bf1-GE-Proton11-14-dfr.c83b028+` |
| `/home/yuzu/项目/vrchat-dfr-linux/dist/dxvk-v3.1.1-235-gf90f1bf1-GE-Proton11-14/dxgi.dll` | `19,953,884` | `2026-12-19 18:41:24.771` | `55a824b9368623e8ff70f9ad532c84300604f99cc3fa6d897ce79c6f08acbef6` | `v3.1.1-235-gf90f1bf1-GE-Proton11-14-dfr.c83b028+` |

*(Previously in `dist/dxvk-v3.1.1-235-gf90f1bf1-GE-Proton11-14/`: Dec 12 `fb77a0f+` DLLs, `23,904,976 B` / `19,907,540 B`, lacking patches `0003`–`0004` and commit `75b5225`.)*

---

## 4. Full Wine + Vulkan Validation + Gaze VRS Co-existence E2E Results

### 4.1 Command & Raw Output

```bash
DXVK_OUTPUT_DIR=/home/yuzu/项目/vrchat-dfr-linux/dist/dxvk-v3.1.1-235-gf90f1bf1-GE-Proton11-14 \
  bash /home/yuzu/项目/vrchat-dfr-linux/scripts/test-wivrn-depth-e2e.sh --with-vrs --validate
```

```text
PASS reversed-1x-noflip: 354 depth frames, 354 probe frames, 354 pings
PASS reversed-4x-noflip: 355 depth frames, 355 probe frames, 355 pings
PASS standard-1x-noflip: 356 depth frames, 356 probe frames, 356 pings
PASS reversed-4x-flip: 355 depth frames, 355 probe frames, 355 pings
ALL PASSED
```

### 4.2 Per-Case Verification Summary

| Test Case | MSAA | Depth Mode | Flip Y | Depth Frames | Probe Frames | WVDP Pings | `validation.log` | Result |
|---|---:|---|---|---:|---:|---:|---:|---|
| `reversed-1x-noflip` | 1x | Reversed-Z | `0` | 354 | 354 | 354 | `0 B` (0 errors) | **PASS** |
| `reversed-4x-noflip` | 4x | Reversed-Z | `0` | 355 | 355 | 355 | `0 B` (0 errors) | **PASS** |
| `standard-1x-noflip` | 1x | Standard-Z | `0` | 356 | 356 | 356 | `0 B` (0 errors) | **PASS** |
| `reversed-4x-flip` | 4x | Reversed-Z | `1` | 355 | 355 | 355 | `0 B` (0 errors) | **PASS** |

### 4.3 Runtime Evidence from DXVK & Validation Logs

- **Hardware / Driver:** `AMD Radeon RX 7900 XTX (RADV NAVI31)`, `radv 26.3.2`.
- **Vulkan Validation Layer:** `VK_LAYER_KHRONOS_validation` loaded and created all 4 fresh `validation.log` files in `/tmp/vrchat-dfr-e2e/wivrn-depth/*/validation.log`, all `0 bytes` (0 validation errors or warnings).
- **DXVK Version & Co-existence Log Excerpts (`reversed-4x-flip/probe_{dxgi,d3d11}.log`):**
  ```text
  info:  DXVK: v3.1.1-235-gf90f1bf1-GE-Proton11-14-dfr.c83b028+
  info:  WivrnDepth: enabled, shm=Z:\tmp\vrchat-dfr-e2e\wivrn-depth\reversed-4x-flip\wivrn_ext_depth udp=29022 fmt=97 near=0.001 far=1000 reversed=-1 flip_y=1 swap_eyes=0
  info:  GazeVRS: init ok, double-buffered, texel 8x8, max tiles 2048x2048, layers 1, async map worker
  info:  WivrnDepth: opened Z:\tmp\vrchat-dfr-e2e\wivrn-depth\reversed-4x-flip\wivrn_ext_depth
  info:  WivrnDepth: first depth frame published to WiVRn
  info:  GazeVRS: promoted stereo pass 2048x1152 layers=1 fmt=97 samples=4 depth=1
  info:  GazeVRS: coarse rate 2x2 (code 5) for 4 sample(s), requested code 5
  ```
  - Confirms both **WiVRn depth export** (`WivrnDepth`) and **Gaze VRS** (`GazeVRS`, including `max tiles 2048x2048` for 16384 px targets from commit `75b5225`) run simultaneously on the same RGBA16F stereo scene pass with zero validation errors and exact 1:1 per-frame flush deduplication.

---

## 5. Read-Only Proton Readiness Check & User Install/Launch Commands

### 5.1 Current Steam / Proton Status (Read-Only Inspection)

```text
$ python3 /home/yuzu/项目/vrchat-dfr-linux/scripts/proton.py doctor
Steam:  /home/yuzu/.local/share/Steam
  ok app 438100 uses 'proton-ge-11-14-rtsp-se4-p13' with gaze DXVK v3.1.1-235-gf90f1bf1-GE-Proton11-14-dfr.fb77a0f+
  ok launch options enable gaze VRS with this config file
No problems found.
```

- **Active VRChat Proton build:** `/home/yuzu/.local/share/Steam/compatibilitytools.d/proton-ge-11-14-rtsp-se4-p13`
  - Ships DXVK commit (`files/lib/wine/dxvk/version`): `f90f1bf180f41356695ddf3df6af62119fb64a3e` (`v3.1.1-235-gf90f1bf1`), matching our newly built `GE-Proton11-14` DLLs!
  - Currently installed DLLs are from **Dec 12** (`v3.1.1-235-gf90f1bf1-GE-Proton11-14-dfr.fb77a0f+`), which predate WiVRn depth export (`0003`/`0004`), the 100 ms `isInUse` fix, and 16384 px VRS (`75b5225`).
  - Original Proton DLLs are already backed up at `files/lib/wine/dxvk/.backup-orig`.
  - **Note on `--dxvk-from`:** Because this custom Proton's `version` file names `proton-ge-11-14-rtsp-se4-p13` (lowercase `proton-ge-` rather than `GE-Proton`), `scripts/proton.py variant()` returns `""`, so `proton.py`'s automatic `dist/` scan skips `-GE-Proton11-14-dfr.` builds. Passing `--dxvk-from` explicitly selects our matching `f90f1bf1` build cleanly without `--force`.

### 5.2 Exact One-Line Command to Install Updated DXVK DLLs

*(Run after closing VRChat; updates the existing `proton-ge-11-14-rtsp-se4-p13` in-place via atomic rename, matching how it is currently configured in Steam):*

```bash
python3 /home/yuzu/项目/vrchat-dfr-linux/scripts/proton.py install --in-place --dxvk-from /home/yuzu/项目/vrchat-dfr-linux/dist/dxvk-v3.1.1-235-gf90f1bf1-GE-Proton11-14 proton-ge-11-14-rtsp-se4-p13
```

*(Optional alternative: omit `--in-place` to create a separate `proton-ge-11-14-rtsp-se4-p13-dfr` compatibility tool instead of updating in place, then restart Steam and select it for VRChat.)*

Verify after installing:

```bash
python3 /home/yuzu/项目/vrchat-dfr-linux/scripts/proton.py doctor
```

Expected version line after install:
`ok app 438100 uses 'proton-ge-11-14-rtsp-se4-p13' with gaze DXVK v3.1.1-235-gf90f1bf1-GE-Proton11-14-dfr.c83b028+`

### 5.3 Exact VRChat Steam Launch Options & Prerequisite Settings

Current VRChat (`app 438100`) launch options detected in Steam `localconfig.vdf`:
```text
OXR_VIEWPORT_SCALE_PERCENTAGE=50 PROTON_DXVK_LEGACY=0 DXVK_GAZE_VRS=1 DXVK_GAZE_CONFIG=/home/yuzu/.config/vrchat-dfr/dfr.conf WINEDLLOVERRIDES="iyuv_32=" DRI_PRIME=1 PROTON_USE_WAYLAND=1 PROTON_USE_XALIA=0 mangohud %command%
```

Updated launch options with **both Gaze VRS and WiVRn Depth Export** enabled (add `DXVK_WIVRN_DEPTH_LOG=1` for 5-second diagnostic stats during initial verification):
```text
OXR_VIEWPORT_SCALE_PERCENTAGE=50 PROTON_DXVK_LEGACY=0 DXVK_GAZE_VRS=1 DXVK_GAZE_CONFIG=/home/yuzu/.config/vrchat-dfr/dfr.conf DXVK_WIVRN_DEPTH=1 DXVK_WIVRN_DEPTH_LOG=1 WINEDLLOVERRIDES="iyuv_32=" DRI_PRIME=1 PROTON_USE_WAYLAND=1 PROTON_USE_XALIA=0 mangohud %command%
```

Prerequisite settings for Quest 3 + VRChat SpaceWarp verification:
1. **WiVRn Server (`~/.config/wivrn/config.json`):** enable `"external-depth": { "enabled": true }` (defaults match DXVK: `/dev/shm/wivrn_ext_depth`, UDP port `9022`).
2. **WiVRn Client (Quest 3):** install freshly rebuilt `WiVRn-debug.apk` and enable **Application SpaceWarp** in headset settings.
3. **VRChat Graphics Settings:** enable **Force Near Clip Plane to 1 mm** (matches default `DXVK_WIVRN_DEPTH_NEAR=0.001`).

---

## 6. Live VRChat Test #1 Discovery & Pre-Clear Capture Fix (2026-12-19)

### 6.1 Root Cause Observed in Live VRChat
- First live VRChat test confirmed the transport/decode pipeline is healthy:
  - Quest 3: `SpaceWarp depth: real=600 marker=0 missing=0 idle=0 forced=0 | rx shards=119100 dup=0 invalid=0 stale=0 decoded=11793 failed=0 evicted=0 queue_drop=0 avg_decode_us=3115`, `FPS=60/120`, `VSnc=2`, `ASW=120`.
  - GazeVRS status (`dfr.conf.status`): `pass=8256x4324 layers=1 fmt=97 samples=1`, `candidate_passes_per_s=727` (~12 passes/frame).
- **Bug:** Inspecting `/dev/shm/wivrn_ext_depth` directly showed **all 4 ring slots (`seq 17005..17008`) contained 100.0% `4095` (`1000.0 m`)** (`0 / 294,912` non-4095 pixels), causing flat far-depth reprojection and dark AppSW artifacts around the moving controller laser ray.
  - VRChat/Unity clears or discards the main scene depth buffer (or overwrites `m_candidate` with a later empty `8256×4324 fmt=97` pass) before `IVRCompositor::Submit` (`FlushRenderingCommands()`).
  - Additionally, Proton sets `DXVK_LOG_LEVEL=none`, silencing `DXVK_WIVRN_DEPTH_LOG=1` messages.

### 6.2 Fixes Exported in `patches/dxvk/0003` & `0004`
- **Per-depth-image `depthWrites` tracking (`DepthImageTrack`, reset per frame):** `noteDepthWrite()` counts depth-writing draws across both depth-only prepasses and color passes; `finishActivePass()` only promotes passes with `dw > 0` (preventing empty post-process/UI passes from overwriting populated scene depth).
- **Pre-clear / pre-discard capture staging:** hooked `clearRenderTarget()`, `clearImageView()`, and `discardImage()` via `wivrnDepthBeforeClear()` to capture the active populated candidate immediately before it is cleared/discarded, staging it into `m_staged` and committing either the live Submit candidate or `m_staged` on `wivrnDepthSubmit()`.
- **Host-visible `.status` diagnostics (`shmPath + ".status"`):** written every ~1 s when `DXVK_WIVRN_DEPTH_LOG=1`, bypassing Proton's `DXVK_LOG_LEVEL=none` to expose `pre_clear`, `submit`, `chosen` pass (`via=...`, `dw=...`, `reversed=...`), and `last_frame_passes`.
- Patch hygiene verified: `scripts/dxvk-patches.sh check` → `ok 0cfe0898`, `/home/yuzu/项目/vrchat-dfr-linux/dxvk` clean.

### 6.3 Rebuilt DLLs & Validation (NOT yet installed — waiting for user to close VRChat)

| File | Size (bytes) | Timestamp (`+0900`) | SHA-256 |
|---|---:|---|---|
| `/home/yuzu/项目/vrchat-dfr-linux/dist/dxvk-v3.1.1-235-gf90f1bf1-GE-Proton11-14/d3d11.dll` | `23,983,356` | `2026-12-19 19:53:49` | `2ceebb996be7aa946b7e4a3045258057a84cb76344d93fbaa2c21abc88ae8b1f` |
| `/home/yuzu/项目/vrchat-dfr-linux/dist/dxvk-v3.1.1-235-gf90f1bf1-GE-Proton11-14/dxgi.dll` | `19,980,736` | `2026-12-19 19:53:49` | `f3502cc534fac13608fd971b571df139fbabd6a81e31d2475eed71b36c052dc3` |

- **Standard E2E (`test-wivrn-depth-e2e.sh --with-vrs --validate`):** **4/4 PASS** (`355/355/355` each), all 4 `validation.log` = **`0 B`**, `wivrn_ext_depth.status` shows `via=submit, dw=4`.
- **Pre-clear E2E (`/tmp/wivrn-preclear-e2e`, `ClearDepthStencilView` right before `FlushRenderingCommands()`, `--with-vrs --validate`):** **4/4 PASS** (`267/267/267`, `266/266/266`), all 4 `validation.log` = **`0 B`**, `wivrn_ext_depth.status` shows `pre_clear=178, submit=0, via=pre_clear, dw=4, latency_ms_avg=2.83`.
