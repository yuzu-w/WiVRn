# SpaceWarp 三端联调与部署手册（WVD1 v2）

> 适用环境：本机 Arch/CachyOS + WiVRn 服务端 + Quest 3 客户端（`org.meumeu.wivrn.local`）+ VRChat（Proton/DXVK）。
> 所有路径、命令、环境变量与属性名均来自当前工作区实际代码与实测环境。

---

## 1. 关键路径速查表

| 用途 | 路径 / 值 |
|---|---|
| WiVRn 仓库 | `/home/yuzu/Android/WiVRn` |
| DXVK 补丁仓库 | `/home/yuzu/项目/vrchat-dfr-linux` |
| DXVK 最新产物目录 | `/home/yuzu/项目/vrchat-dfr-linux/dist/dxvk-v3.1.1-235-gf90f1bf1-GE-Proton11-14/{d3d11.dll,dxgi.dll}` |
| Proton 管理脚本 | `/home/yuzu/项目/vrchat-dfr-linux/scripts/proton.py` |
| VRChat 使用的 Proton | `/home/yuzu/.local/share/Steam/compatibilitytools.d/proton-ge-11-14-rtsp-se4-p13` |
| Proton 内 DXVK DLL 目录 | `.../proton-ge-11-14-rtsp-se4-p13/files/lib/wine/dxvk/x86_64-windows/` |
| WiVRn 配置 | `/home/yuzu/.config/wivrn/config.json`（含 `"external-depth": { "enabled": true }`） |
| Systemd 服务单元 | `/usr/lib/systemd/user/wivrn.service` |
| Systemd 覆盖配置 | `/home/yuzu/.config/systemd/user/wivrn.service.d/override.conf` |
| 服务端本地编译产物 | `/home/yuzu/Android/WiVRn/build-server/server/wivrn-server`（自动发现 `build-server/openxr_wivrn-dev.json`） |
| Arch 本地打包 | `/home/yuzu/Android/WiVRn/build-pkg/PKGBUILD`（源为 `git+file:///home/yuzu/Android/WiVRn#branch=main`，**仅打包已 commit 内容**） |
| Quest 3 APK 产物 | `build/outputs/apk/release/WiVRn-release-unsigned.apk`、`WiVRn-release-signed.apk` |
| `adb` / `apksigner` | `/home/yuzu/Android/Sdk/platform-tools/adb`、`/home/yuzu/Android/Sdk/build-tools/36.0.0/apksigner` |
| Debug 签名 keystore | `/home/yuzu/.android/debug.keystore`（口令 `android`） |
| Quest 3 包名 | `org.meumeu.wivrn.local` |
| 共享内存 IPC / 状态文件 | `/dev/shm/wivrn_ext_depth`（`WVD1` v2，192 B `SlotHeader`）、`/dev/shm/wivrn_ext_depth.status`（1 s 更新） |
| UDP ping | `127.0.0.1:9022` |

---

## 2. 三端构建与部署（复制即用）

### 2.1 部署 DXVK DLL 到 VRChat 的 Proton

```bash
python3 /home/yuzu/项目/vrchat-dfr-linux/scripts/proton.py install --in-place \
  --dxvk-from /home/yuzu/项目/vrchat-dfr-linux/dist/dxvk-v3.1.1-235-gf90f1bf1-GE-Proton11-14 \
  proton-ge-11-14-rtsp-se4-p13

# 校验安装结果与 Steam 启动项
python3 /home/yuzu/项目/vrchat-dfr-linux/scripts/proton.py doctor
ls -la /home/yuzu/.local/share/Steam/compatibilitytools.d/proton-ge-11-14-rtsp-se4-p13/files/lib/wine/dxvk/x86_64-windows/{d3d11,dxgi}.dll
```

### 2.2 编译并热切换 WiVRn 服务端（免打包）

```bash
cd /home/yuzu/Android/WiVRn
cmake --build build-server -j$(nproc)
```

> **注意**：不要只编单个 `wivrn-server` 目标，否则 `build-server/_deps/monado-build/` 下的 `libopenxr_wivrn.so` 与 `libmonado_wivrn.so.0.0.0` 会停留在旧的 git 版本号，触发 Monado IPC 版本校验失败，导致 `wayvr` / OpenXR 客户端无法创建实例。

联调期编辑 `/home/yuzu/.config/systemd/user/wivrn.service.d/override.conf`：

```ini
[Service]
ExecStart=
ExecStart=/home/yuzu/Android/WiVRn/build-server/server/wivrn-server
Environment=MESA_VK_DEVICE_SELECT=1002:744c!
Environment=RADV_PERFTEST=lowlatencyenc
Environment=WIVRN_RESIDUAL_FLOW=0
```

重新加载并重启服务：

```bash
systemctl --user daemon-reload
systemctl --user restart wivrn
systemctl --user status wivrn --no-pager
```

> 联调结束后如需切回系统包 `/usr/bin/wivrn-server`，删除 `override.conf` 中两行 `ExecStart` 并执行 `daemon-reload && restart wivrn`；如需固化到系统包，先 `git commit` 到 `main`，再在 `build-pkg/` 执行 `makepkg -si`。

### 2.3 编译、签名并覆盖安装 Quest 3 Release APK

> **重要**：只要修改了 `common/wivrn_packets.h`，`protocol_version` 就会变化，必须同步更新服务端与 Quest 3 APK。

```bash
cd /home/yuzu/Android/WiVRn
./gradlew assembleRelease --offline

/home/yuzu/Android/Sdk/build-tools/36.0.0/apksigner sign \
  --ks /home/yuzu/.android/debug.keystore \
  --ks-pass pass:android \
  --key-pass pass:android \
  --out build/outputs/apk/release/WiVRn-release-signed.apk \
  build/outputs/apk/release/WiVRn-release-unsigned.apk

adb devices -l
adb install -r build/outputs/apk/release/WiVRn-release-signed.apk
adb shell dumpsys package org.meumeu.wivrn.local | grep lastUpdateTime
```

---

## 3. 联调配置与动态开关速查

### 3.1 Quest 3 实时属性（每 45 帧轮询生效，无需重编/重启）

保守基线（关闭残差光流、开启全量 `app_delta`）：

```bash
adb shell setprop debug.wivrn.spacewarp_residual 0
adb shell setprop debug.wivrn.spacewarp_app_delta_mode 1
adb shell getprop | grep -i wivrn
```

全部已支持的 `debug.wivrn.spacewarp_*` 属性（来源：[stream_spacewarp.cpp](file:///home/yuzu/Android/WiVRn/client/scenes/stream_spacewarp.cpp#L712-L772)）：

| 属性 | 默认值 | 说明 |
|---|---|---|
| `debug.wivrn.spacewarp_enabled` | HMD traits | 总开关 |
| `debug.wivrn.spacewarp_app_delta_mode` | `1` | `0=off`，`1=full`（MV 与 XR `appSpaceDeltaPose` 均启用），`2=mv_only`（XR 置单位阵），`3=inverted_xr`（XR 取逆） |
| `debug.wivrn.spacewarp_residual` | `1` | 是否叠加残差光流（**保守基线请显式设为 `0`**） |
| `debug.wivrn.spacewarp_residual_scale` | `1.0` | 残差缩放系数（限幅 `[-4.0, 4.0]`） |
| `debug.wivrn.spacewarp_force_const_depth` | `0` | 强制回退 Stage 1 恒定深度 |
| `debug.wivrn.spacewarp_debug_force_skip` | HMD traits | 强制下发 `FRAME_SKIP` |
| `debug.wivrn.spacewarp_min_depth_m` | `default_min_depth_m` | 真实深度最小截断距离（米） |
| `debug.wivrn.spacewarp_depth_scale` | `1.0` | 解码后深度乘数（诊断用，限幅 `[0.01, 100.0]`） |
| `debug.wivrn.spacewarp_mv_flip` | HMD traits | MV 轴翻转调试掩码 |
| `debug.wivrn.spacewarp_const_depth_m` | HMD traits | 恒定深度距离（米） |
| `debug.wivrn.spacewarp_near_z` / `spacewarp_far_z` | HMD traits | 恒定深度模式裁剪面 |

### 3.2 WiVRn 服务端环境变量

| 变量 | 默认值 | 说明 |
|---|---|---|
| `WIVRN_RESIDUAL_FLOW` | `0` | 残差光流计算：`0`=关，`1`=仅半帧率时开，`2`=始终开（保守基线设为 `0`） |
| `WIVRN_EXT_DEPTH_WAIT_US` | `2500` | 同步路径等待外部深度微秒数（限幅 `[0, 20000]`） |
| `WIVRN_EXT_DEPTH_LATE_MS` | `12.0` | 异步按帧配对允许迟到毫秒数（限幅 `[0, 30]`） |
| `WIVRN_SPACEWARP_MAX_DEPTH_DIM` | `384` | 下发给生产者/捕获的最大深度分辨率 |
| `WIVRN_SPACEWARP_DEPTH_FILTER` | 非 `nearest` | 原生深度降采样滤波；`nearest` 为单点采样 |
| `WIVRN_SPACEWARP_DEPTH_PRECISION` | 默认值 | 原生深度量化位宽 |
| `WIVRN_SPACEWARP_DEPTH_FORMAT` | `d16_log_depth` | `standard` 切为标准深度格式 |
| `WIVRN_SPACEWARP_DEPTH_COMPRESSION` | 默认值 | 深度压缩模式 |
| `WIVRN_FORCE_DEPTH_CAPTURE` | `0` | `1`=无客户端 sink 时也保留捕获用于性能分析 |

### 3.3 VRChat Steam 启动项与 DXVK 环境变量

当前已验证可用的 Steam 启动项参考（在 Steam UI 中修改，**不要在 Steam 运行时直接改 `localconfig.vdf`**）：

```text
OXR_VIEWPORT_SCALE_PERCENTAGE=100 PROTON_DXVK_LEGACY=0 DXVK_GAZE_VRS=1 DXVK_GAZE_CONFIG=/home/yuzu/.config/vrchat-dfr/dfr.conf DXVK_WIVRN_DEPTH=1 DXVK_WIVRN_DEPTH_LOG=1 WINEDLLOVERRIDES="iyuv_32=" DRI_PRIME=1 PROTON_USE_WAYLAND=1 PROTON_USE_XALIA=0 mangohud %command%
```

常用深度导出选项（完整说明见 DXVK 仓库 [wivrn-depth-export.md](file:///home/yuzu/%E9%A1%B9%E7%9B%AE/vrchat-dfr-linux/docs/wivrn-depth-export.md)）：

- `DXVK_WIVRN_DEPTH=1`：总开关。
- `DXVK_WIVRN_DEPTH_POSE=1`：默认开启，从 VS 常量缓冲导出立体 `viewMatrix[2][12]` 与 `ipdWorld`。
- `DXVK_WIVRN_DEPTH_NEAR` / `DXVK_WIVRN_DEPTH_FAR`：**保持不设置**，以启用 `P` 矩阵自动裁剪面反推（含 Infinite Far）；仅在排查时手动覆盖。
- `DXVK_WIVRN_DEPTH_FILTER=nearest`：可选，用于对比消除默认 `4×4 min-depth` 导致的前景边缘光晕。
- `DXVK_WIVRN_DEPTH_LOG=1`：每 5 s 打印日志，每 1 s 刷新 `/dev/shm/wivrn_ext_depth.status`。

---

## 4. 三端实时日志与验收指标

```bash
# 1) DXVK 状态文件（每 1 s 更新）
watch -n 1 cat /dev/shm/wivrn_ext_depth.status

# 2) WiVRn 服务端日志
journalctl --user -u wivrn -f | grep -E "External depth|SpaceWarp app_delta|error|WARN"

# 3) Quest 3 客户端 logcat
adb logcat -v time | grep -E "SpaceWarp|XR_FB_space_warp"
```

关键观察点：

- **DXVK `.status`**：确认 `pose=ok`、`pose_flags`（预期含 `verified_by_vp` 与 `lh_world`）、`ipd` 与 `near/far` 合理、drops 低。
- **WiVRn 服务端（每 5 s）**：
  `SpaceWarp app_delta: ok=... first=... no_pose=... mismatch=... teleport=... other_rej=... scale=...`
  - 正常身高下 `scale` 应接近 `1.0`，缩放 Avatar 时跟随变化；`mismatch` 与 `other_rej` 应接近 `0`。
- **Quest 3 客户端（每 10 s）**：
  `SpaceWarp depth: real=... marker=... missing=... idle=... forced=... delta(used/none/mis/rej/off)=...`
  - 平滑移动/转向期间 `used` 应占主导；`real` 稳定增长且无大量 `missing`/`marker`。
- **免重编符号校准（平滑摇杆移动 / 平滑转向）**：
  逐项切换 `adb shell setprop debug.wivrn.spacewarp_app_delta_mode 0|1|2|3`，观察画面重影/拉扯方向确认 Quest 3 compositor 对 `appSpaceDeltaPose` 的符号约定（`0` 关闭，`1` 默认全量，`2` 仅 MV，`3` XR 取逆）。

---

## 5. 本地单元测试与 E2E 速查

WiVRn 端（在 `/home/yuzu/Android/WiVRn` 下执行）：

```bash
# 外部深度 IPC（含 WVD1 v2 192B 位姿、Infinite Far、mock_external_depth.py、seqlock 压测）
g++ -std=c++23 -O2 -pthread \
  -Iserver -Icommon \
  -Ibuild-server/_deps/monado-src/src/xrt/auxiliary \
  -Ibuild-server/_deps/monado-src/src/xrt/include \
  -Ibuild-server/_deps/monado-build/src/xrt/include \
  tests/test_external_depth.cpp \
  server/driver/external_depth.cpp \
  common/spacewarp_codec.cpp \
  build-server/_deps/monado-build/src/xrt/auxiliary/os/libaux_os.a \
  build-server/_deps/monado-build/src/xrt/auxiliary/util/libaux_util.a \
  -lz -o /tmp/test_external_depth && /tmp/test_external_depth

# 6DoF app_space_delta_pose 跟踪器
g++ -std=c++23 -O2 -Wall -Wextra -Werror -Wno-missing-field-initializers -Wno-unused-parameter -Wno-sign-compare \
  -Icommon -Iserver/driver -isystem external \
  tests/test_spacewarp_app_delta.cpp common/smp.cpp common/crypto.cpp -lcrypto \
  -o /tmp/test_spacewarp_app_delta && /tmp/test_spacewarp_app_delta

# 协议与分片
g++ -std=c++23 -O2 -Wall -Wextra -Wpedantic -Wundef -Werror \
  -Wno-missing-field-initializers -Wno-unused-parameter -Wno-sign-compare \
  -Icommon -Iserver/driver -isystem external \
  tests/test_spacewarp_sharding.cpp common/smp.cpp common/crypto.cpp -lcrypto \
  -o /tmp/test_spacewarp_sharding && /tmp/test_spacewarp_sharding

# 客户端深度接收与重组
g++ -std=c++23 -O2 -Wall -Wextra -Wpedantic -Wundef -Werror \
  -Wno-missing-field-initializers -Wno-unused-parameter -Wno-sign-compare \
  -Icommon -Iclient/scenes -Iserver/driver -isystem external \
  tests/test_spacewarp_depth_receiver.cpp client/scenes/spacewarp_depth_receiver.cpp \
  common/spacewarp_codec.cpp common/smp.cpp common/crypto.cpp \
  -lz -lcrypto -lspdlog -lfmt -pthread -o /tmp/test_spacewarp_depth_receiver && /tmp/test_spacewarp_depth_receiver
```

DXVK 端（在 `/home/yuzu/项目/vrchat-dfr-linux` 下执行）：

```bash
bash scripts/test-gaze-bridge.sh
DXVK_OUTPUT_DIR=dist/dxvk-v3.1.1-235-gf90f1bf1-GE-Proton11-14 \
  bash scripts/test-wivrn-depth-e2e.sh --validate --verbose
```

---

## 6. 常见坑位与回退

- **无法连接到 Monado / WiVRn / SteamVR（`wayvr` 报错 `No more backends to try`）**：如果日志出现 `ERROR [ipc_client_check_git_tag] Monado client library version ... does not match service version ...`，说明 `wivrn-server` 与 `build-server/_deps/monado-build/src/xrt/targets/openxr/libopenxr_wivrn.so` / `libmonado_wivrn.so.0.0.0` 版本号不一致。运行 `cmake --build build-server -j$(nproc)` 同步编译全部目标，再 `systemctl --user restart wivrn` 即可。
- **残差光流未关干净**：检查 `override.conf` 是否残留 `WIVRN_RESIDUAL_FLOW=1`，以及 Quest 3 是否残留 `debug.wivrn.spacewarp_residual=1`（源码默认 `1`）。
- **协议握手失败**：改动 `common/wivrn_packets.h` 后如果只更新了一端，`protocol_version` 不匹配会直接拒连；必须同时更新 `wivrn-server` 和 Quest 3 APK。
- **以为改了代码但跑的还是旧服务端**：`build-pkg/PKGBUILD` 只从 `main` 分支已 commit 的提交构建；开发期未 commit 时务必确认 `override.conf` 的 `ExecStart` 指向 `build-server/server/wivrn-server`。
- **`adb install -r` 报签名冲突（`INSTALL_FAILED_UPDATE_INCOMPATIBLE`）**：不要直接 `adb uninstall`（会清除客户端配对数据），先确认是不是漏用 `/home/yuzu/.android/debug.keystore` 签名。
- **恢复系统服务端**：删除 `/home/yuzu/.config/systemd/user/wivrn.service.d/override.conf` 中的 `ExecStart=` 与 `ExecStart=/home/yuzu/Android/WiVRn/build-server/server/wivrn-server` 两行，再运行 `systemctl --user daemon-reload && systemctl --user restart wivrn`。
