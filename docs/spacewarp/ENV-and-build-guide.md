# WiVRn SpaceWarp Environment & Build Guide

> Verified by `verifier` on `2026-12-19` in `/home/yuzu/Android/WiVRn` (base commit `f3c19410` on `main`).
> This document is the single source of truth for exact build commands, toolchain versions, compression library availability, and sandbox/offline caveats across Linux client, Linux server, and Android APK builds.

---

## 1. Host Toolchain & Header Versions

| Component | Version / Path | Notes |
|---|---|---|
| Workspace | `/home/yuzu/Android/WiVRn` | `main` @ `f3c19410` + local modifications in `client/scenes/stream.{cpp,h}` |
| OS / Arch | Linux (`x86_64`, CachyOS/Arch) | — |
| CMake (Host) | `4.5.1` (`/usr/bin/cmake`) | Minimum required by `CMakeLists.txt`: `3.28` |
| CMake (Android SDK) | `3.31.5` (`/home/yuzu/Android/Sdk/cmake/3.31.5/bin/cmake`) | Pinned in `build.gradle` (`externalNativeBuild.cmake.version = '3.31.5'`) |
| Ninja | Host `1.13.2` (`/usr/bin/ninja`) / Android SDK (`/home/yuzu/Android/Sdk/cmake/3.31.5/bin/ninja`) | All configured presets use Ninja |
| Host Compilers | `/usr/bin/c++` (GCC), `/usr/bin/clang++` | C++23 (`CMAKE_CXX_STANDARD 23`) |
| Warning Policy | **`WIVRN_WERROR=ON`** | Active in `build-client`, `build-server`, `CMakePresets.json` (`base`), and `build.gradle` (`-Wall -Wextra -pedantic -Wundef -Werror`) |
| Host Vulkan Headers | `1.4.370` (`/usr/include/vulkan/vulkan_core.h`) | Server requires `>= 1.4.304` |
| **Android Vulkan Headers** | **`1.3.268.0`** (`.cxx/*/*/arm64-v8a/Vulkan-Headers-vulkan-sdk-1.3.268.0/include`) | **Important:** Client code MUST remain compatible with Vulkan `1.3.268` headers (not 1.4-only APIs) |
| Host OpenXR Headers | `1.1.60` (`/usr/include/openxr/openxr.h`) | Defines `XR_FB_space_warp` (spec v2) & `XR_EXT_frame_synthesis` (spec v1) |
| **Android OpenXR Headers** | **`1.1.59`** (`.cxx/*/*/arm64-v8a/_deps/openxr_loader-src/include/openxr/openxr.h`) | Defines `XR_FB_space_warp` (spec v2) & `XR_EXT_frame_synthesis` (spec v1) |
| Java / JDK | OpenJDK `25.0.5.1` (`/usr/lib/jvm/java-25-openjdk`) | Only JDK installed in `/usr/lib/jvm` |
| Gradle / AGP | Gradle `8.13` / AGP `8.13.0` | Wrapper dist & AGP plugin already cached in `~/.gradle/` |
| Android SDK / NDK | SDK `/home/yuzu/Android/Sdk`, NDK `29.0.14206865` | Platforms: `android-34`, `android-37.0`; Build-tools: `35.0.0`, `36.0.0`; `local.properties` sets `sdk.dir=/home/yuzu/Android/Sdk` |
| ADB | `37.0.1-15733141` (`/home/yuzu/Android/Sdk/platform-tools/adb`) | Requires writable `$HOME/.android` (or `HOME=/tmp`) & USB access |
| Asset Tools | `rsvg-convert` (`/usr/bin/rsvg-convert`), `ktx` (`/usr/bin/ktx`) | Required for client builds |

---

## 2. Exact Build Commands

### 2.1 Desktop / Linux Client (`build-client`)
Pre-configured with `CMAKE_BUILD_TYPE=Debug`, `Ninja`, `WIVRN_BUILD_CLIENT=ON`, `WIVRN_WERROR=ON`, `WIVRN_USE_SYSTEM_BOOST=ON`, `WIVRN_USE_SYSTEM_OPENXR=ON`, `WIVRN_USE_SYSTEM_LIBKTX=ON`.

```bash
# Incremental build (works offline & in sandbox)
cmake --build build-client
# or directly:
ninja -C build-client

# Output binary:
#   build-client/bin/wivrn

# Reconfigure from preset (only if CMakeCache is invalidated):
cmake --preset client
```

### 2.2 Linux Server (`build-server`)
Pre-configured with `CMAKE_BUILD_TYPE=RelWithDebInfo`, `Ninja`, `WIVRN_BUILD_SERVER=ON`, `WIVRN_BUILD_SERVER_LIBRARY=ON`, `WIVRN_BUILD_WIVRNCTL=ON`, `WIVRN_WERROR=ON`, encoders `NVENC/VAAPI/Vulkan/x264=ON`, `PipeWire=ON`, Monado cached in `build-server/_deps/monado-src`.

```bash
# Incremental build (works offline & in sandbox)
cmake --build build-server
# or directly:
ninja -C build-server

# Output binaries:
#   build-server/server/wivrn-server
#   build-server/tools/wivrnctl/wivrnctl
```

> **Stage 2 Build Flag Alert (`server/CMakeLists.txt` line 55):**
> Currently `server/CMakeLists.txt` explicitly sets:
> ```cmake
> set(XRT_FEATURE_OPENXR_LAYER_DEPTH OFF)
> ```
> To accept native `XR_KHR_composition_layer_depth` layers from OpenXR PCVR apps in Stage 2, this option must be switched to `ON` (requiring a CMake reconfigure of Monado in `build-server`).

Other existing server/dashboard build directories:
- `build-server-tracing/` (`WIVRN_USE_PERFETTO=ON`)
- `build-dashboard/` (Qt6 dashboard + server)

### 2.3 Android Client (`arm64-v8a` Native & APK)

Existing pre-configured Android CMake native build directories (with all FetchContent `_deps` including OpenXR `1.1.59`, Boost `1.89.0`, OpenSSL `3.6.0`, curl, prebuilt Android `libktx 4.4.2`, and Vulkan-Headers `1.3.268.0` already populated):
- **Release (`RelWithDebInfo`)**: `.cxx/RelWithDebInfo/4u1im2a3/arm64-v8a`
- **Debug (latest)**: `.cxx/Debug/176o5b2l/arm64-v8a`

#### Fast Native Android Cross-Compile Verification (Offline / Sandbox-Friendly)
Compiles `libwivrn.so` for `arm64-v8a` using Android NDK 29 clang + Android-only source files (`client/android/*`, `client/decoder/android/*`, `client/audio/android/*`) and Vulkan `1.3.268` headers:

```bash
# Release native compile check:
/home/yuzu/Android/Sdk/cmake/3.31.5/bin/ninja -C .cxx/RelWithDebInfo/4u1im2a3/arm64-v8a

# Debug native compile check:
/home/yuzu/Android/Sdk/cmake/3.31.5/bin/ninja -C .cxx/Debug/176o5b2l/arm64-v8a
```

#### Full APK Packaging via Gradle
```bash
# Debug APK (auto-signed with debug key -> build/outputs/apk/debug/WiVRn-debug.apk)
./gradlew assembleDebug --offline

# Release APK (no signingKeyPassword in gradle.properties / no ks.keystore in repo root,
# so outputs build/outputs/apk/release/WiVRn-release-unsigned.apk unless signing is configured)
./gradlew assembleRelease --offline
```

**Sandbox / Environment Caveats for Gradle & ADB:**
1. Inside the agent sandbox, `/home/yuzu/.gradle`, `/home/yuzu/.android`, and `/home/yuzu/Android/Sdk` are **read-only**, and there is no network access.
2. Gradle 8.13 (`~/.gradle/wrapper/dists/gradle-8.13-bin/.../bin/gradle`) and AGP 8.13.0 are already cached locally and run on OpenJDK `25.0.5.1`, so `--offline` APK builds work from the host user shell (or with writable Gradle home / outside sandbox) **as long as no new Maven or CMake `FetchContent` downloads are added**.
3. `adb` crashes in sandbox unless `$HOME/.android` is writable (e.g. `HOME=/tmp adb --version`), and communicating with a connected Quest 3 / PICO requires host USB/network access outside the sandbox.

---

## 3. Shader Compilation Pipeline

Installed host tools:
- **`glslangValidator`**: `11:16.7.0` (`/usr/bin/glslangValidator`) — **used by CMake**
- **`spirv-opt`**: `/usr/bin/spirv-opt` — invoked when `WIVRN_OPTIMIZE_SHADERS=ON` (default)
- **`glslc`**: `2026.5` (`/usr/bin/glslc`) — installed, not invoked by CMake
- **`hexdump`**: used to embed SPIR-V uint32 words into generated `<target>_shaders.cpp`

How `cmake/CompileGLSL.cmake` (`wivrn_compile_glsl`) works:
- Runs `Vulkan::glslangValidator -V --target-env <env> -S <stage> -D<STAGE>_SHADER <file>` → optional `spirv-opt -O` → `hexdump` into `<target>_shaders.cpp` exposing `extern const std::map<std::string, std::vector<uint32_t>> shaders;`.
- **Client (`client/CMakeLists.txt` L156–158)**:
  - Automatically discovers all `*.glsl` via `file(GLOB_RECURSE VULKAN_SHADERS CONFIGURE_DEPENDS "*.glsl")` with default `TARGET_ENV vulkan1.0`.
  - Naming convention:
    - `<name>.vert.glsl` / `<name>.frag.glsl` / `<name>.comp.glsl` → compiled as that single stage, map key = `<name>.<stage>` (e.g. `foo.frag.glsl` → key `"foo.frag"`).
    - `<name>.glsl` (without stage suffix) → compiled **twice**, once as `vert` (`-DVERT_SHADER`, key `"<name>.vert"`) and once as `frag` (`-DFRAG_SHADER`, key `"<name>.frag"`).
  - Note: Adding a new `.glsl` file under `client/shaders/` is picked up automatically via `CONFIGURE_DEPENDS`, triggering a quick CMake glob recheck.
- **Server (`server/CMakeLists.txt` L276–281)**:
  - Explicit list of compute shaders compiled with `TARGET_ENV vulkan1.3` (`layer.comp`, `compositor/shaders/foveation.comp`). New server shaders must be added explicitly to the `wivrn_compile_glsl(wivrn-server ... SHADERS ...)` list.

---

## 4. Unit Tests & Test Binaries

- **CTest**: Not enabled (`enable_testing()` / `add_test()` are absent from `CMakeLists.txt`).
- **`WIVRN_BUILD_TEST`** (default `OFF`): Only enables two utility test binaries in `common/CMakeLists.txt` when building server or dashboard:
  - `list-apps` (`common/test_application.cpp`)
  - `vdf` (`common/utils/vdf.cpp` with `-DWIVRN_BUILD_TEST`)
- **`common/wivrn_serialization_ut.cpp`**: Standalone serialization test file exists in `common/`, not currently wired into `common/CMakeLists.txt`. Can be compiled directly with `c++ -std=c++23 -Icommon -Iexternal` for packet serialization checks.

---

## 5. Compression Library Availability Matrix (Critical for Stage 2)

Checked across Host Linux (`/usr/include`, `/usr/lib`, `pkg-config`), `build-client/_deps`, `build-server/_deps`, Android NDK `29.0.14206865` sysroot, and `.cxx/*/*/arm64-v8a/_deps`:

| Library | Host Linux (Server & Desktop Client) | Android NDK 29 Sysroot / `.cxx/_deps` | Currently Linked by WiVRn? | Offline Integration Effort |
|---|---|---|---|---|
| **`zlib`** | **Installed** (`1.3.1.zlib-ng`, `/usr/include/zlib.h`, `/usr/lib/libz.so`, `pkg-config zlib`) | **Built-in NDK sysroot** (`sysroot/usr/include/zlib.h`, `libz.so` / `libz.a` for API 21–35; already found by CMake in `.cxx` as `v1.3.0.1`) | Found by curl/Boost on Android, not directly linked by `wivrn` or `wivrn-server` | **Zero downloads** (`find_package(ZLIB REQUIRED)` → `ZLIB::ZLIB` on both Linux & Android) |
| **`lz4`** | **Installed** (`1.11.1`, `/usr/include/lz4.h`, `/usr/lib/liblz4.so`, `pkg-config liblz4`) | **NOT available** in NDK sysroot or `.cxx/_deps` | No | **Low (offline-safe if vendored):** `lz4.h` + `lz4.c` (BSD-2-Clause, 2 files) in `external/` requires zero network; or `FetchContent` (requires network on first configure) |
| **`zstd`** | **Installed** (`1.6.0`, `/usr/include/zstd.h`, `/usr/lib/libzstd.so`, `pkg-config libzstd`) | **NOT available** in NDK sysroot or `.cxx/_deps` (not exposed by Android `libktx.so`) | No (only transitive via LibArchive on server) | **Medium:** Requires `FetchContent` (network) or vendoring multi-file sources |
| **`Boost::iostreams`** | **Installed** (`Boost 1.92.0`) | Built in `.cxx/_deps/boost-build` (`Boost 1.89.0`, `BOOST_IOSTREAMS_ENABLE_ZLIB=ON`) | Linked by `wivrn-common-server` only (NOT `wivrn` client) | Unnecessary overhead vs direct `ZLIB::ZLIB` or `lz4` |

### Takeaway for Stage 2 Compression Selection
- **Zero-dependency / fastest integration:** `ZLIB::ZLIB` (e.g. `compress2(..., level=1)` or raw deflate) works out-of-the-box on both Linux and Android NDK with zero new external dependencies.
- **Lowest latency / highest throughput on mobile CPU (Quest 3 XR2 Gen 2):** Vendored `lz4.c` + `lz4.h` under `external/` (or system `liblz4` on Linux + vendored fallback on Android) — sub-millisecond decompression and works completely offline without modifying Gradle/FetchContent downloads.
- **Warning:** Any Stage 2 design MUST NOT assume `liblz4` or `libzstd` exists in the Android NDK sysroot.
