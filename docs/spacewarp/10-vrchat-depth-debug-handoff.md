# VRChat Live Real-Depth Debug Handoff

> **Snapshot:** `2026-12-19 20:10 +0900`
> **Index:** [PROGRESS.md](PROGRESS.md) | **Verification Log:** [99-verification-log.md](99-verification-log.md) | **Prior DXVK Report:** [09-dxvk-fix-and-e2e-report.md](09-dxvk-fix-and-e2e-report.md)

This document captures the exact live state of Stage 3 VRChat real-depth debugging so a new session can resume in one step without re-investigating.

---

## 1. Session Snapshot

### Repositories & Hard Rules
- **WiVRn:** `/home/yuzu/Android/WiVRn` (`main` @ `f3c19410`, uncommitted changes).
  - Pre-existing staged baseline in `client/scenes/stream.{h,cpp}` **MUST** remain byte-identical:
    ```bash
    git diff --cached -- client/scenes/stream.h client/scenes/stream.cpp | sha256sum
    # Expect: c71ea2291b829463dd076d1f9ba6923274b7af651c5e9f50311720d97154ab98
    ```
- **DXVK fork:** `/home/yuzu/项目/vrchat-dfr-linux` (`main` @ `c83b028`, uncommitted modifications in):
  - `patches/dxvk/0003-dxvk-Add-WiVRn-depth-export-sources.patch` (`57,839 B`)
  - `patches/dxvk/0004-dxvk-Hook-WiVRn-depth-export-into-rendering.patch` (`11,825 B`)
  - `dxvk/` submodule is clean at `0cfe0898`; `scripts/dxvk-patches.sh check` reports `ok 0cfe0898`.
  - *Note:* `0004` had a 1-line manual edit (`view->image().ptr()` → `view->image()`), so `git am -k -3` passes cleanly even though its `index` hash line is cosmetic.
- **Rules (`AGENTS.md`):**
  - Never submit PRs, report issues, comment on, or interact with project issues.
  - Never run `git commit`, `git push`, `git add`, `git reset`, or `git checkout --` in either repo unless explicitly asked.

### Hardware & Live Environment
- **Host GPU:** AMD Radeon RX 7900 XT/XTX (`Navi 31`, `1002:744c`, RADV; iGPU `Radeon 610M`).
- **Quest 3 (`192.168.1.48:5555`):**
  - Installed APK: `/home/yuzu/Android/WiVRn/build/outputs/apk/debug/WiVRn-debug.apk` (`63,880,021 B`, `2026-12-19 19:28:32 +0900`, sha256 `c98b291dc3a2af8b5717ec1b64319b58a1594fdbb191990aa482c7c4dcacebd8`).
  - Includes: default `spacewarp_mv_flip = 2`, `VSnc=2` `runtime_throttled` fix, `-O3` on `common/spacewarp_codec.cpp`, branch-free `med_zigzag_split_decode()`, `avg_decode_us=` telemetry.
- **WiVRn Server:**
  - Running `/home/yuzu/Android/WiVRn/build-server/server/wivrn-server` (`task-276` in prior session; restart if no longer running).
  - `external-depth.enabled = true`, SHM `/dev/shm/wivrn_ext_depth` (`4,194,688 B`), UDP `9022`, `384x384` per eye, `12-bit`, `d16_log_depth` (`format=1`), `zlib_med_bs` (`compression=2`), `max_age=35ms`, `timeout=200ms`.
- **VRChat (`app 438100`, live PID during Test #2 was `749120`):**
  - Proton: `proton-ge-11-14-rtsp-se4-p13`, `PROTON_VR_RUNTIME=/opt/xrizer`, `MESA_VK_DEVICE_SELECT=1002:744c`.
  - Relevant env vars verified in `/proc/<pid>/environ`:
    - `DXVK_GAZE_VRS=1`
    - `DXVK_GAZE_CONFIG=/home/yuzu/.config/vrchat-dfr/dfr.conf`
    - `DXVK_WIVRN_DEPTH=1`
    - `DXVK_WIVRN_DEPTH_LOG=1`
    - `DXVK_LOG_LEVEL=none` *(forced by Proton — which is why `.status` file bypass was added)*
  - VRChat Graphics Settings: **Force Near Clip Plane = 1 mm** (`0.001 m`, matching default `DXVK_WIVRN_DEPTH_NEAR=0.001`).
- **Installed DXVK DLLs** (installed in-place into `proton-ge-11-14-rtsp-se4-p13`; `proton.py doctor` confirmed `ok app 438100 uses 'proton-ge-11-14-rtsp-se4-p13' with gaze DXVK v3.1.1-235-gf90f1bf1-GE-Proton11-14-dfr.c83b028+` / `No problems found.`):
  - `/home/yuzu/项目/vrchat-dfr-linux/dist/dxvk-v3.1.1-235-gf90f1bf1-GE-Proton11-14/d3d11.dll`: `23,983,356 B`, `2026-12-19 19:53:49 +0900`, sha256 `2ceebb996be7aa946b7e4a3045258057a84cb76344d93fbaa2c21abc88ae8b1f`
  - `/home/yuzu/项目/vrchat-dfr-linux/dist/dxvk-v3.1.1-235-gf90f1bf1-GE-Proton11-14/dxgi.dll`: `19,980,736 B`, `2026-12-19 19:53:49 +0900`, sha256 `f3502cc534fac13608fd971b571df139fbabd6a81e31d2475eed71b36c052dc3`

---

## 2. Already Proven Working (Do Not Re-Test Unless Code Changes)

1. **Stage 0 & Stage 1 on Quest 3:** `FPS=60/120`, `VSnc=2`, `DiscardFrame=0`, `XR_FB_space_warp`, `mv_flip=2`, `ASW=120 Type=App`.
2. **Stage 2+3 Mock External Depth E2E on Quest 3:**
   - `--pattern boxes --fps 65 --frames 650`: `601/601` real hits, `avg_decode_us=2912` (`2.91 ms`), `dup=0 invalid=0 stale=0 failed=0 evicted=0 queue_drop=0`, `ASW=117–121`, clean 200 ms timeout fallback.
   - `--pattern ramp --fps 65 --frames 325` (67 shards / `89,906 B` worst case): `300/300` real hits, derived `ramp`-only avg decode `~4.96 ms`, `queue_drop=0`, `ASW=116–121`.
3. **Stage 3 DXVK Wine E2E on this exact RX 7900 + RADV GPU (`--with-vrs --validate`, `0 B` `validation.log`):**
   - **8/8 PASS:** 4/4 standard `test-wivrn-depth-e2e.sh` (`dfmt=130`, `fmt=97`, `samples=1/4`, `reversed=0/1`, `flip=0/1`, `via=submit`; verified `/tmp/vrchat-dfr-e2e/wivrn-depth/reversed-1x-noflip/wivrn_ext_depth.status`) + 4/4 pre-clear probe (`/tmp/wivrn-preclear-e2e/d3d11_preclear_probe.cpp`, `via=pre_clear`).
4. **Live VRChat → DXVK → SHM → WiVRn Server → Quest 3 Transport & Decode Pipeline (Test #2):**
   - Quest 3 `WiVRn` (`20:01:24.758`):
     `SpaceWarp depth: real=599 marker=1 missing=0 idle=0 forced=0 | rx shards=502948 dup=0 invalid=0 stale=0 decoded=86027 failed=0 evicted=0 queue_drop=0 avg_decode_us=3072`
   - Quest 3 `VrApi`:
     `FPS=60/120–61/120, Tear=0–1, Early=16–29, Stale=0–2, VSnc=2, ASW=112–121, Type=App, App=4.03–4.50ms, GPU%=0.81–0.83, CPU%=0.54–0.62`

---

## 3. Active Bug — Live VRChat SHM Depth Is Still 100% `4095` (`1000.0 m`)

- **User visual report (Test #2):** `"手柄射线依然有问题"` — expected while depth is still constant `1000 m`. *(Note: even after real depth works, fast-moving independent controller laser rays may still show minor Stage-4 dynamic-object-MV artifacts since Stages 2–3 compute camera 3D MV only; re-evaluate visually after depth is non-4095.)*
- **Live `/dev/shm/wivrn_ext_depth` dump (`20:01:55`):**
  - `CTRL: (826562135, 1, 4194688, 1, 384, 384, 1, 12, 2, 0, 229015, ...)`
  - `PROD: (826562135, 1, 0, 0, 88932, 452)` *(note: `prod[2]` = `latest_slot` = `0`, `prod[4]` = `latest_seq` = `88932`)*
  - All 4 slots (`fseq=88930..88933`, `384x384 dfmt=1 bits=12 flg=0x3 near=[0.0010,0.0010] far=[1000.0,1000.0]`):
    `non4095=0/294912 (0.0%)`, `zero=0`, `q=[4095, 4095, 4095, 4095, 4095, 4095, 4095, 4095, 4095]`.
- **Live `/dev/shm/wivrn_ext_depth.status` (`20:01:06` & `20:01:42`):**
  ```text
  shm=open
  captured=270
  published=270
  pre_clear=0
  submit=270
  dropped=0
  no_slot=0
  inactive=0
  latency_ms_avg=7.16507
  latency_ms_max=9.92
  chosen=8256x4324 layers=1 samples=1 fmt=97 dfmt=130 reversed=1 dw=742 via=submit
  last_frame_passes=13
  pass[0]=8256x4324 layers=1 samples=1 fmt=0 dfmt=130 img=1940215264 dw=326 cleared=1 cval=0
  pass[1]=8256x4324 layers=1 samples=1 fmt=0 dfmt=130 img=1940215264 dw=465 cleared=0 cval=0
  pass[2]=8256x4324 layers=1 samples=1 fmt=97 dfmt=130 img=8197015952 dw=250 cleared=0 cval=0
  pass[3]=8256x4324 layers=1 samples=1 fmt=97 dfmt=130 img=8197015952 dw=490 cleared=0 cval=0
  pass[4]=8256x4324 layers=1 samples=1 fmt=97 dfmt=130 img=8197015952 dw=708 cleared=0 cval=0
  pass[5]=8256x4324 layers=1 samples=1 fmt=97 dfmt=130 img=8197015952 dw=710 cleared=0 cval=0
  pass[6]=8256x4324 layers=1 samples=1 fmt=97 dfmt=130 img=8197015952 dw=714 cleared=0 cval=0
  pass[7]=8256x4324 layers=1 samples=1 fmt=97 dfmt=130 img=8197015952 dw=740 cleared=0 cval=0
  pass[8]=8256x4324 layers=1 samples=1 fmt=97 dfmt=130 img=8197015952 dw=740 cleared=0 cval=0
  pass[9]=8256x4324 layers=1 samples=1 fmt=97 dfmt=130 img=8197015952 dw=740 cleared=0 cval=0
  pass[10]=8256x4324 layers=1 samples=1 fmt=97 dfmt=130 img=8197015952 dw=742 cleared=0 cval=0
  pass[11]=8256x4324 layers=1 samples=1 fmt=43 dfmt=130 img=1859341152 dw=1 cleared=0 cval=0
  pass[12]=1631x805 layers=1 samples=1 fmt=43 dfmt=130 img=1805726416 dw=0 cleared=0 cval=0
  ```
- **Live `/home/yuzu/.config/vrchat-dfr/dfr.conf.status`:**
  `enabled=1 gaze=live source=open candidate_passes_per_s=717 foveated_passes_per_s=717 pass=8256x4324 layers=1 fmt=97 samples=1 coarse=2x2 mid=2x2 texel=8x8`.

### Mathematically Ruled Out
- The compute shader `dxvk_wivrn_depth.glsl` **did execute** and host read back its output (`0x0fff` everywhere, not zero-initialized `0x0000`).
- With `reversed=1, near=0.001, far=1000`, `code == 4095` at all `294,912` pixels proves every single `texelFetch()` across all ~4.72M taps returned `d <= 1.7e-9` (`0.0`).
- `pre_clear=0` and `via=submit` prove neither `clearRenderTarget()` (which backs D3D11 `ClearDepthStencilView` and `DiscardView`/`DiscardView1`), nor `clearImageView()`, nor `discardImage()` was called on `img=8197015952` between `pass[10]` and `wivrnDepthSubmit()`.
- `dfmt=130` (`VK_FORMAT_D32_SFLOAT_S8_UINT`) + `fmt=97` + `samples=1` + `layers=1` + `reversed=1` + `via=submit` + `DXVK_GAZE_VRS=1` + RADV RX 7900 **already passed** in `test-wivrn-depth-e2e.sh` (`/tmp/vrchat-dfr-e2e/wivrn-depth/reversed-1x-noflip/wivrn_ext_depth.status`).
- `cleared=0` on `pass[2]` is explained by `flushClears(true)` flushing a deferred clear of `img=8197015952` out-of-pass when `pass[0]` (`img=1940215264`) starts — so `img=8197015952` was cleared before `pass[2]`.

---

## 4. Top 4 Suspects & One-Shot Diagnostic Plan

### Suspects
1. **`depthTarget.view` in `pass[2..10]` is read-only (`D3D11_DSV_READ_ONLY_DEPTH`) or has non-zero `layerIndex`/`mipIndex` or `extent != fbSize`:**
   - `0004` `commitGraphicsState()` checks `m_state.dyn.depthStencilState.depthWrite()` without checking `vk::getWritableAspectsForLayout(depthTarget.view->info().layout) & VK_IMAGE_ASPECT_DEPTH_BIT`.
   - `wivrnDepthDispatch()` hardcodes `mipIndex=0, layerIndex=0` (`0004:138-140`).
2. **`view->getDescriptor()` returning `nullptr` in `wivrnDepthDispatch()` (Vulkan null descriptor reads `0.0`!):**
   - `0004:133-162` creates a local `Rc<DxvkImageView> view` (`viewType=2D_ARRAY`, `format=capture.image->info().format`, `usage=SAMPLED_BIT`, `aspects=DEPTH_BIT`) without checking `view->getDescriptor() != nullptr`.
   - Also `view` is destroyed at function exit while only `capture.image` is tracked (`m_cmd->track(capture.image, ...)` — verify whether `m_storage->createImageView` keeps the descriptor alive on RADV's descriptor-buffer/heap path).
3. **`img=8197015952` is overwritten/cleared/discarded between `pass[10]` and `wivrnDepthSubmit()` via an unhooked path, OR `pass[0..1]` (`img=1940215264`) is the real populated depth buffer:**
   - Check `copyImage`, `resolveImage`, `initImage`, or another `DxvkContext` / `xrizer` interop.
   - Note that `pass[0..1]` (`fmt=0`, `img=1940215264`, `cleared=1 cval=0`, `dw=465`) looks like Unity's depth prepass (`_CameraDepthTexture`), while `pass[2..10]` (`fmt=97`, `img=8197015952`, `cleared=0`, `dw=742`) is the color pass.
4. **`img=8197015952` layout/usage/flags differ from E2E:**
   - E2E tested `DXGI_FORMAT_D24_UNORM_S8_UINT` with `D3D11_BIND_DEPTH_STENCIL` only; Unity typically creates `DXGI_FORMAT_R32G8X24_TYPELESS` with `D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE` (or `shared=true`, different `VK_IMAGE_CREATE_*` flags, or `m_unifiedLayoutEnabled == false`).

### Recommended One-Shot Diagnostic Patch (in `0003`/`0004`)
Add these diagnostics in one edit/rebuild/install/launch cycle to pinpoint the root cause immediately:
1. In `PassDiag` / `.status`, print for every pass:
   `imgExtent=WxH`, `imgLayers`, `imgMips`, `imgUsage=0x...`, `imgFlags=0x...`, `unified=0|1`, `vLayer`, `vMip`, `vLayout`, `dWritable=0|1` (`(vk::getWritableAspectsForLayout(depthTarget.view->info().layout) & VK_IMAGE_ASPECT_DEPTH_BIT) != 0`).
2. In `wivrnDepthDispatch()`, record `descNull=0|1`, `srcLayout`, `dstLayout`. In `publish()`, compute a quick CPU summary of the readback buffer and write to `.status`: `px_min=`, `px_max=`, `px_non4095=`.
3. Add temporary debug env toggles:
   - `DXVK_WIVRN_DEPTH_CAPTURE_AT_PASS_END=1`: dispatch immediately in `finishActivePass()` (proves whether `img=8197015952` is populated right after `pass[10]` vs already zero).
   - `DXVK_WIVRN_DEPTH_PREFER_FMT0=1`: test capturing `pass[0..1]` (`img=1940215264`).
4. Hook/count `copyImage` and `resolveImage` targeting `m_candidate.image` in `.status` (`copies=`, `resolves=`).
5. Rebuild, run E2E, install into Proton, relaunch VRChat, and read `/dev/shm/wivrn_ext_depth.status`:
   ```bash
   bash /home/yuzu/项目/vrchat-dfr-linux/scripts/build-dxvk.sh
   bash /home/yuzu/项目/vrchat-dfr-linux/scripts/test-wivrn-depth-e2e.sh --with-vrs --validate
   python3 /home/yuzu/项目/vrchat-dfr-linux/scripts/proton.py install --in-place \
     --dxvk-from /home/yuzu/项目/vrchat-dfr-linux/dist/dxvk-v3.1.1-235-gf90f1bf1-GE-Proton11-14 \
     proton-ge-11-14-rtsp-se4-p13
   python3 /home/yuzu/项目/vrchat-dfr-linux/scripts/proton.py doctor
   ```

---

## 5. Copy-Paste Ready Inspection Commands

```bash
# 1. DXVK status file
cat /dev/shm/wivrn_ext_depth.status

# 2. All 4 SHM slots + stereo ASCII silhouettes (uses corrected ProducerHeader field order)
python3 -c '
import mmap, struct, numpy as np
with open("/dev/shm/wivrn_ext_depth", "rb") as f:
    mm = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
    ctrl = struct.unpack_from("<IIIIHHBBBBQqI5I", mm, 0)
    prod = struct.unpack_from("<IIIIQQ8I", mm, 64)
    print("CTRL:", ctrl[:13])
    print("PROD:", prod[:6])
    latest_slot = prod[2]
    for s in range(4):
        off = 128 + s * 1048640
        hdr = struct.unpack_from("<IIQqQHHBBH2f2fII", mm, off)
        sseq, flg, fseq, pts, echo, w, h, dfmt, bits, r0, n0, n1, f0, f1, sz, r1 = hdr
        if w == 0 or h == 0:
            print(f"slot {s}: empty")
            continue
        arr = np.frombuffer(mm, dtype=np.uint16, count=2*w*h, offset=off+64).reshape(2, h, w)
        nz = np.count_nonzero(arr != 4095)
        z0 = np.count_nonzero(arr == 0)
        qs = np.quantile(arr, [0, 0.01, 0.05, 0.25, 0.5, 0.75, 0.95, 0.99, 1.0])
        mark = "*" if s == latest_slot else ""
        print(f"slot {s}{mark}: sseq={sseq} fseq={fseq} echo={echo} {w}x{h} dfmt={dfmt} bits={bits} flg=0x{flg:x} near=[{n0:.4f},{n1:.4f}] far=[{f0:.1f},{f1:.1f}] non4095={nz}/{arr.size} ({100*nz/arr.size:.1f}%) zero={z0} q={[int(x) for x in qs]}")
    off = 128 + latest_slot * 1048640
    hdr = struct.unpack_from("<IIQqQHHBBH2f2fII", mm, off)
    w, h = hdr[5], hdr[6]
    arr = np.frombuffer(mm, dtype=np.uint16, count=2*w*h, offset=off+64).reshape(2, h, w)
    chars = "@%#*+=-:. "
    for eye in (0, 1):
        print(f"--- Eye {eye} ASCII (min={arr[eye].min()} max={arr[eye].max()} med={int(np.median(arr[eye]))}) ---")
        for r in np.linspace(0, h-1, 20, dtype=int):
            row = arr[eye, r, np.linspace(0, w-1, 48, dtype=int)]
            line = "".join(chars[min(9, int(v * 10 // 4096))] for v in row)
            print(f"{r:3d}: {line}")
'

# 3. Quest 3 SpaceWarp + VrApi logs
adb -s 192.168.1.48:5555 logcat -d -t 4000 -s WiVRn VrApi -e "SpaceWarp|real-depth|DiscardFrame|FPS=|ASW=|error|Error|WARN"

# 4. Install + verify DXVK (close VRChat first)
python3 /home/yuzu/项目/vrchat-dfr-linux/scripts/proton.py install --in-place \
  --dxvk-from /home/yuzu/项目/vrchat-dfr-linux/dist/dxvk-v3.1.1-235-gf90f1bf1-GE-Proton11-14 \
  proton-ge-11-14-rtsp-se4-p13 && \
python3 /home/yuzu/项目/vrchat-dfr-linux/scripts/proton.py doctor
```

---

## 6. Post-Fix Finalization Checklist

1. Verify non-4095 real depth quantiles and upright stereo ASCII silhouettes matching the user's VRChat view (`DXVK_WIVRN_DEPTH_FLIP_Y=1` vs `0`, `DXVK_WIVRN_DEPTH_SWAP_EYES=0` vs `1`).
2. Compare VRChat near/far parallax vs `adb shell setprop debug.wivrn.spacewarp_force_const_depth 1`, and check controller laser ray artifacts with real depth active.
3. Record final VRChat real-depth metrics, latency, bandwidth, and visual observations in:
   - [PLAN-spacewarp.md](../PLAN-spacewarp.md) §6.3
   - [99-verification-log.md](99-verification-log.md)
   - [09-dxvk-fix-and-e2e-report.md](09-dxvk-fix-and-e2e-report.md)
   - [PROGRESS.md](PROGRESS.md)
4. Remind user to remove `DXVK_WIVRN_DEPTH_LOG=1` once verified; clean up `/tmp/wivrn-preclear-e2e` (and remove any temporary diagnostic toggles added in §4).

---

## 7. Update `2026-12-19 20:30 +0900` — Diagnostic Build Ready (Not Yet Installed)

The one-shot diagnostics of §4 are built into `0003`/`0004` (regenerated with `git format-patch` from a scratch clone; `0001`/`0002` untouched; `dxvk-patches.sh check` → `ok 0cfe0898`). Previous patches backed up in the session scratchpad only.

- **New DLLs** (`dist/dxvk-v3.1.1-235-gf90f1bf1-GE-Proton11-14/`, `2026-12-19 20:25:10`):
  - `d3d11.dll` `23,997,111 B` sha256 `b5af603a9da1594729f15da41687057ca31ef5f38e77710c06557532a14f5805`
  - `dxgi.dll` `19,998,587 B` sha256 `1f7fe1a9120401b73ab3b70a0ea9bc8ab0177c5f7e49ce834daf0ba34db4c5a4`
  - patches: `0003` `66,423 B` (`a065ad79…`), `0004` `12,895 B` (`62f0b610…`)
- **E2E:** `DXVK_OUTPUT_DIR=…/dist/dxvk-v3.1.1-235-gf90f1bf1-GE-Proton11-14 test-wivrn-depth-e2e.sh --with-vrs --validate` → **4/4 PASS**, validation clean (first attempt failed `VUID-VkCopyImageToBufferInfo2-srcImage-07973` on MSAA → probe now single-sample only).
  - Note: the E2E script defaults to `dist/dxvk` (plain build); pass `DXVK_OUTPUT_DIR` for the GE-Proton variant.
- **Not installed yet:** VRChat (PID `749120`) was still running with the old DLLs.

### New diagnostics (all only with `DXVK_WIVRN_DEPTH_LOG=1`)
- `.status` `chosen=… pass=<idx> img=<ptr>`.
- `codes: n= min= max= non_qmax=`: CPU summary of the shader output actually published.
- `probe: n= nonzero= one= dmin= dmax=`: **raw D32 depth of 3 full-width rows (h/4, h/2, 3h/4) read with `vkCmdCopyImageToBuffer` (via `copyImageToBufferHw`)** right before the shader dispatch, so it bypasses the view, descriptor and shader. `DXVK_WIVRN_DEPTH_PROBE=0` disables it (default = LOG).
- Per pass: `vrs=` (gaze VRS attached the shading rate image), `ie=WxHxLmM`, `iu=` usage, `if=` create flags, `il=` image default layout, `vl=` DSV view layout, `vmip`, `vlayer=base+count`, `dwr=` (DSV layout writable for depth).
- `DXVK_WIVRN_DEPTH_FORCE_PASS=N`: capture the depth image of pass index N of each frame (as numbered in `.status`), ignoring the color filter and the depth-write requirement (e.g. `N=1` for the `fmt=0` prepass, `img=1940215264` in Test #2).
- Reference (E2E reversed-1x): `probe: nonzero=6144 dmin=9.9e-05 dmax=0.000999`, `codes: min=2047 max=2730`, `pass[0] … vrs=1 iu=0x27 il=1 vl=3 dwr=1`.

### How to read the live result
| `probe` | `codes` | Meaning |
|---|---|---|
| `nonzero>0` | all `4095` | Image has depth, **shader/view/descriptor path is broken** (suspect 2) |
| `nonzero=0` | all `4095` | Image really is 0 at Submit time → suspects 1/3/4/VRS: check `dwr`, `vl`, `vrs`, then `FORCE_PASS` |

New suspect 5: **RADV stores attachment-VRS rates in the depth buffer's HTILE on RDNA2/3.** Test live without a relaunch: set `enabled = 0` in `~/.config/vrchat-dfr/dfr.conf` (applied while running), wait 2 s, then re-read `.status` and the SHM slots; `enabled = 1` restores it.

## 8. Live Test #3 (`2026-12-19 20:29 +0900`, diagnostic build of §7 installed)

Different world than Test #2: no `fmt=0` prepass; scene passes `pass[0..8]` all on `img=8243161872`, then `pass[9]` (`fmt=43`, other image, `dw=1`) and `pass[10]` (`1631x805`).

- `chosen=… dw=298 via=submit pass=8 img=8243161872`
- `codes: n=294912 min=4095 max=4095 non_qmax=0`
- **`probe: n=24768 nonzero=0 dmin=0 dmax=0`** → the raw transfer copy is zero too: **the depth image really is all 0.0 at Submit. Shader/view/descriptor (suspect 2) is ruled out.**
- All scene passes: `vrs=1 ie=8256x4324x1m1 iu=0x27 if=0x0 il=1 vl=3 dwr=1`: same image setup as E2E, DSV writable, layer/mip 0 (suspect 1's read-only/layer part and suspect 4 ruled out).
- **Gaze VRS off live** (`enabled = 0`, `dfr.conf.status enabled=0`, all passes `vrs=0`): still `probe nonzero=0`, `codes` all 4095 → **VRS/HTILE (suspect 5) ruled out**. Config restored to `enabled = 1`.
- No scene pass has `cleared=1`, yet `dw` restarts each frame (clear flushed out-of-pass, hooked).

New lead: `noteDepthWrite()` counts draws with `depthWrite()` even when `depthTest()` is off, and Vulkan writes no depth without the test. So `dw=298` may count draws that write nothing.

### Next build (built + E2E 4/4 PASS, validation clean, not installed yet)
Per pass in `.status`: `draws= t=` (test on) `w=` (write on) `tw=` (test+write) `ops=0x…` (bit per `VkCompareOp` of test+write draws; `0x80` = ALWAYS, `0x40` = GEQUAL, `0x4` = GREATER) `vpmin=[lo,hi] vpmax=[lo,hi]` (viewport 0 depth range over draws).
- `d3d11.dll` sha256 `0e3f47e3ff4d619711f7c228a7fe3af98bb53173442048d5b07561e93c04985c`, `dxgi.dll` sha256 `7f736016db2eea3ddb08f5c3349470b6e32cba1d08729528823822adeb7cc1b1`

## 9. Live Test #4 (`2026-12-19 20:34 +0900`, draw-state build) — Root Cause Found

`pass[0..5]` on `img=1950653408` (scene), `chosen … pass=5`, `probe nonzero=0`, codes all 4095 again. Draw state:
- `pass[0]`: `draws=108 t=108 w=108 tw=108 ops=0xc0` (GEQUAL + ALWAYS), `pass[1]`: `tw=26 ops=0x50` (GREATER + GEQUAL), `pass[2]`: 14 test-only draws (transparents), **`pass[5]`: `draws=6 tw=2 ops=0x80` (ALWAYS)**. Viewport depth always `[0,1]`.
- **Root cause:** Unity clears single-pass stereo depth with a fullscreen **depth test ALWAYS + depth write** draw (one per eye → the 2 ALWAYS draws in `pass[5]`; also the ALWAYS in `pass[0]` = frame-start clear). No D3D11 clear call is made, so no scene pass ever shows `cleared=1`, and the clear hooks never fire. A later camera (depth-only clear flags) wipes the scene depth to far (`0.0`) before Submit.

### Fix (built, E2E 4/4 PASS, validation clean; not yet live-tested)
- `commitGraphicsState()` (first thing, before pipeline/render pass setup): if the bound DSV draw has depth test on + write on + `VK_COMPARE_OP_ALWAYS`, and its image has had **depth-tested non-ALWAYS writes** since the last clear (`DepthImageTrack::testedWrites`), it is treated as a clear: `wivrnDepthBeforeClear()` → pre-clear capture (ends/resumes the render pass), then tracking resets.
- The E2E scene itself draws with ALWAYS (`ops=0x80`), so `testedWrites=0` there and the path is not triggered (`draw_clear=0`); E2E only proves no regression.
- `.status` `draw_clear=` counts triggers; `DXVK_WIVRN_DEPTH_DRAW_CLEAR=0` disables it.
- DLLs: `d3d11.dll` sha256 `7ff83f56100f071b6d1db0f1a6774a5a12f37cfbe4d9087cd47ff16b21554717`, `dxgi.dll` sha256 `e8246856481b8669257d925ad07fcd76b82cbb963048fc2de77d9aee01de86fb`.
- Expected live: `draw_clear>0`, `via=pre_clear`, `probe nonzero>0`, codes `non_qmax>0`.
- Known risk: avatar shaders with `ZTest Always` + `ZWrite On` would trigger an early capture (partial depth); refine (e.g. fullscreen check) if seen.

## 10. Live Test #5 (`2026-12-19 20:39 +0900`, draw-clear fix installed) — Real Depth Works

- `.status`: `pre_clear=158 submit=0 dropped=0`, `chosen=8256x4324 … dw=350 via=pre_clear`, **`codes: min=1724 max=4095 non_qmax=294659/294912`**, **`probe: nonzero=24768/24768 dmin=0.000161 dmax=0.00286`**.
- `draw_clear` grows ≈ 46/s ≈ 1 per frame (the depth-only clear camera; `pass[7] tw=2 ops=0x80`), so one extra render-pass split per frame.
- SHM slot: `384x384 flg=0x3`, quantiles `[1663,1699,1763,1887,2107,2228,2351,4095,4095]` → `0.27 / 0.38 / 0.58 / 1.22 / 1.84 / 2.78 m` (min/5/25/50/75/95 %).
- ASCII silhouettes: **upright** (near floor at the bottom, `DXVK_WIVRN_DEPTH_FLIP_Y=1` default correct) and **eyes in the right order** (a near object sits further left in eye 1 = right eye; `SWAP_EYES=0` correct).
- Quest 3 `WiVRn`: `SpaceWarp depth: real=450 marker=0 missing=0 … decoded=151611 failed=0 evicted=1 queue_drop=0 avg_decode_us=3029`.
- Quest 3 `VrApi`: `FPS=45–46/90, Tear=0–3, Stale=0, VSnc=2, App=4.1–4.35ms, GPU%=0.40–0.50`. Display at **90 Hz** in this run (Test #2 was 120 Hz). Half rate as designed, not a regression; refresh setting to be confirmed with the user.
- Pending: user visual check (near/far parallax, controller laser rays), then §6 finalization (doc updates, remove `DXVK_WIVRN_DEPTH_LOG=1`, decide whether the probe/`FORCE_PASS` diagnostics stay).

## 11. Black Image Up Close With Real Depth (`2026-12-19 20:55–21:25 +0900`)

- User report + recording `/sdcard/Oculus/VideoShots/org.meumeu.wivrn.local-20261219-205501-0.mp4`: with the head inside/very close to an avatar, large parts of the view turn black (up to 94 % near-black at 4.8 s).
- User A/B: black **only with SpaceWarp (half rate) on**; `debug.wivrn.spacewarp_force_const_depth=1` → no black. So real depth only a few cm from the eye triggers it (huge camera MVs + depth pinned to the swapchain near plane 0.05 m → ASW shows black).
- **Fix (client):** `spacewarp_depth.frag.glsl` clamps the decoded depth to `max(out_near, min_depth)` for both `gl_FragDepth` and the MV; `min_depth` comes in the former `reserved` push constant (`min_depth_bits`, float bits). Live property `debug.wivrn.spacewarp_min_depth_m` (`stream_spacewarp.{h,cpp}`, `default_min_depth_m`).
- Live tuning by the user: `0.2` no black, `0.1` no black, `0.05` (= swapchain near plane, i.e. no floor) black again → **default set to `0.1 m`**.
- Files: `client/shaders/spacewarp_depth.frag.glsl`, `client/scenes/stream_spacewarp.h`, `client/scenes/stream_spacewarp.cpp` (staged `stream.{h,cpp}` baseline hash unchanged `c71ea229…`).

## 12. Near-Object Ghosting on Head Translation (`2026-12-19 21:30 +0900`, open)

- User: strong ghosting of near objects on left/right/up/down head translation in VRChat; **WayVR (server-internal depth path) looks much better** → suspect the VRChat/DXVK path, not the client MV math.
- Live A/B (real depth on): `mv_flip=34` (zero MV) much worse; `mv_flip=10` (MV × 0.5, also halves rotation) worse; default `mv_flip=2` best. Override cleared.
- SHM timing (8 s poll): depth published `~21.3 ms` after the server frame id advances, server frame interval `22.2 ms` (45 fps); `server_frame_at_publish − echo`: `0` ×215, `1` ×145 → publication lands right at the frame boundary, so off-by-one depth/color pairing is likely part of the time.
- Candidates: (1) depth scale wrong (VRChat's real near ≠ 0.001 → translation parallax off by a constant factor, rotation unaffected); (2) depth one frame late vs color; (3) depth/colour mapping mismatch (texture bounds / FOV of the submitted eye image).
- New diagnostic (APK built, not installed): `debug.wivrn.spacewarp_depth_scale` (default 1.0, 0.01–100) multiplies both encoding planes → every decoded depth scales linearly.
- `22:20` Controlled test in WayVR (no real depth there: client log has no `SpaceWarp depth:` line, constant 2 m in use): static desktop window placed at the constant-depth distance → **stable under head translation**; wrong constant depth → speed-proportional ghosting. **Client MV pipeline (poses, sign, scale) is correct.** `depth_scale` 0.5/2/4 in VRChat: no improvement.
- The VRChat "near-object ghosting" observations so far were made on moving things (own hand waved in front of the eyes, own avatar hair) = object motion, not covered before Stage 4. Pending: head-translation test on static VRChat scenery. Server pairing diagnostics (`External depth pairing` log, `WIVRN_EXT_DEPTH_WAIT_US`) built in `build-server`, not running yet.
- `22:40` Whole-image judder in VRChat was the leftover `debug.wivrn.spacewarp_depth_scale=0.5` from the scale test; reset to 1 → fine. Server pairing log (`WIVRN_EXT_DEPTH_WAIT_US=5000`): `lag 0:226/5 s, ready=225–226, waited≤1, missed=0` → depth/colour pairing is consistent, no off-by-one.
