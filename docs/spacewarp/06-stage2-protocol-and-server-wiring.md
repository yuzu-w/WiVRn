# Wave 3A — Stage 2 Protocol (`wivrn_packets.h`) & Server Session Wiring

- **Status:** `DONE` (server + dashboard build clean, unit test passes). **The client does not build until Wave 3B lands** (see §6).
- **Date:** 2026-12-19
- **Base:** `main` @ `f3c19410` + the uncommitted Wave 1/2 work (all of it kept; nothing committed, the index was not touched)
- **Blueprint:** `02-stage2-server-protocol-design.md` §3.2–3.3 and §5; `05-stage2-server-and-stage3-ipc-impl.md` §2.2

---

## 1. Files

| File | Change |
|---|---|
| `common/wivrn_packets.h` | Includes `spacewarp_codec.h`. Adds `from_headset::headset_info_packet::space_warp_description` and the `space_warp` field. Adds `to_headset` aliases for the codec enums, adds `to_headset::spacewarp_data_shard`, and appends it **at the end** of `to_headset::packets` |
| `server/driver/spacewarp_sharding.h` (**new**, header only) | `spacewarp_clamp_dims()`, `spacewarp_shard_count()`, `spacewarp_emit_shards()`. Has no Vulkan or Monado dependencies, so the unit test can use it directly |
| `server/driver/wivrn_session.h` / `.cpp` | `update_spacewarp_depth()`, `send_spacewarp_depth()` (the depth sink), a reconnect check, and calls at startup, on settings change, on pause and in the destructor |
| `server/compositor/compositor.h` / `.cpp` | New `disable_spacewarp_depth(bool even_if_forced = false)` and `depth_capture_forced()`. Nothing else changed |
| `tests/test_spacewarp_sharding.cpp` (**new**) | Protocol and sharding unit tests |

`common/wivrn_serialization.h` is unchanged: Boost.PFR reflection handles every new type.

---

## 2. Protocol definitions (exact, for Wave 3B)

### 2.1 `from_headset::headset_info_packet`
The new field sits between `system_name` and `language`. Designated initializers that only name `language`/`country`/`variant` (as in `client/scenes/stream.cpp:250`) still compile.
```cpp
	std::string system_name;

	// XR_FB_space_warp support (Application SpaceWarp), nullopt when unsupported/disabled
	struct space_warp_description
	{
		uint16_t width;  // XrSystemSpaceWarpPropertiesFB::recommendedMotionVectorImageRectWidth
		uint16_t height; // XrSystemSpaceWarpPropertiesFB::recommendedMotionVectorImageRectHeight

		bool operator==(const space_warp_description &) const = default;
	};
	std::optional<space_warp_description> space_warp;

	// Used for the application list
	std::string language;
```

### 2.2 `to_headset` enums and shard
The enums are the codec's own types (`common/spacewarp_codec.h`, namespace `wivrn`). `to_headset` re-exports them, so `wivrn::to_headset::spacewarp_depth_format` and `wivrn::spacewarp_depth_format` are the **same type**:
```cpp
using spacewarp_depth_format = wivrn::spacewarp_depth_format; // d16_unorm_standard = 0, d16_log_depth = 1
using spacewarp_compression = wivrn::spacewarp_compression;   // none = 0, lz4_med_bs = 1, zlib_med_bs = 2
using spacewarp_flags = wivrn::spacewarp_flags;               // discontinuity = 1, has_mv = 2, external_src = 4, infinite_far = 8

class spacewarp_data_shard
{
public:
	inline static constexpr size_t max_payload_size = 1360;
	inline static constexpr uint16_t max_shards = 256;

	uint64_t frame_idx;     // == video_stream_data_shard::frame_idx (compositor frame.rendering.id)
	uint16_t shard_idx;     // [0, total_shards - 1]
	uint16_t total_shards;  // 1 <= total_shards <= max_shards (0 is invalid)

	struct header_t         // present on shard_idx == 0 ONLY
	{
		uint16_t width;                      // per-eye px (0 for discontinuity-only)
		uint16_t height;                     // per-eye px (0 for discontinuity-only)
		std::array<float, 2> near_z;         // per-eye, meters
		std::array<float, 2> far_z;          // per-eye, meters
		uint32_t uncompressed_size;          // 4 * W * H, or 0 for discontinuity-only
		spacewarp_depth_format depth_format;
		spacewarp_compression compression;
		uint8_t precision_bits;              // 10..16
		uint8_t flags;                       // spacewarp_flags bitmask
	};
	std::optional<header_t> header;

	std::span<uint8_t> payload;  // compressed bytes of this shard
	data_holder data;            // MUST stay last (zero-copy receive buffer)
};
```
**Layout choice:** this follows §3.3 of the design doc, which puts the metadata in an `optional<header_t>` on shard 0 only. The Wave 3A task text listed the fields flat; the design doc's layout was used because it saves 28 B on every shard after the first. It also adds `depth_format`, which the task's list left out but the client needs to decode the depth. Field names and types are identical to `wivrn::encoded_depth_frame`.

### 2.3 Wire format and versioning
- `serialized_size(header_t) == 28`: the struct has no padding and is serialized trivially.
- Worst-case datagram for shard 0 with a full payload is **1412 B**: 8 IV + 1 variant + 8 + 2 + 2 + 1 optional + 28 + 2 span size + 1360 payload. This was measured by the test. It is below the 1452 B IPv6 MTU and the 2048 B `UDP::receive_raw()` slot.
- `wivrn::protocol_version` changes automatically through the Boost.PFR hash. `protocol_revision` stays at `2`. Both builds were compiled from the same `common/` and measured:
  - `HEAD` (`f3c19410`): `0xd1e19df450318e7e`
  - Wave 3A: `0xb04c9192c73e9108`

  Server, dashboard and APK must be rebuilt together. `server/wivrn_ipc.h` carries `headset_info_packet`, so the server↔dashboard IPC also needs a matching build.

---

## 3. Server session wiring

### 3.1 Gating: `wivrn_session::update_spacewarp_depth(fps_divider)`
Capture is enabled when `headset_info.space_warp` is set **and** either `fps_divider > 1` or `WIVRN_FORCE_DEPTH_CAPTURE=1` is set. In every other case it is disabled.

When enabled:
1. The recommended size is checked and clamped with `spacewarp_clamp_dims()`:
   - a zero width or height means it is rejected (a warning is logged and capture stays disabled);
   - otherwise each side is clamped to `[64, 1024]` and rounded down to an even number.
2. `compositor::configure_spacewarp_depth(w, h, sink)` applies the final cap of `WIVRN_SPACEWARP_MAX_DEPTH_DIM` (default 384), with each side again clamped to at least 64 and kept even.
3. The function returns early if the same size is already active and `has_depth_capture()` is true, so an unrelated settings change does not rebuild the Vulkan resources.

`disable_spacewarp_depth()` resets `depth_cap` and `external_depth` and joins the sender thread outside `depth_mutex`. When forced capture is on, it only clears the sink, so profiling keeps working.

Call sites:

| Path | Call |
|---|---|
| Initial session setup | End of `wivrn_session::wivrn_session()`: `update_spacewarp_depth(get_info().settings.fps_divider)`. This replaces any capture the compositor constructor created from config or the force flag that had no network sink |
| Runtime `fps_divider` change | `operator()(const settings_changed &)` → `update_spacewarp_depth(settings.fps_divider)` |
| Reconnect | `pause_session()` stops depth streaming. `reconnect()` replays `(*this)(headset_info.settings)`, which turns it back on |
| Refresh-rate change (`refresh_rate_changed`) | No call needed: this changes `set_framerate` only, not `fps_divider` or `space_warp`. `compositor::layer_commit()` already reads `fps_divider` live for each frame |
| Teardown | First statement of `~wivrn_session()`: `compositor.disable_spacewarp_depth(true)` |

Reconnect validation: `refuse |= prev_info.space_warp != info.space_warp;` is added to `validate_headset_info()` under "headset features".

### 3.2 Sink: `wivrn_session::send_spacewarp_depth(const encoded_depth_frame &)`
- With UDP, `max_payload` is `spacewarp_data_shard::max_payload_size` (1360). In TCP-only mode (`!connection->has_stream()`) it is `UINT32_MAX`, so a frame goes out as a single shard, the same way `video_encoder::SendData` handles TCP.
- `spacewarp_emit_shards()` behaviour:
  - **Discontinuity-only** (discontinuity flag set and payload empty): emits exactly one shard with `shard_idx=0`, `total_shards=1`, a header with `uncompressed_size=0` (forced), `payload={}`, `width=height=0`, and the flags passed through (for example `discontinuity|external_src`).
  - **Normal frame:** splits the payload into chunks of at most 1360 B, with `total_shards = ceil(size/1360)`. Only shard 0 carries the header.
  - **Overflow guard:** if more than `max_shards` (256) shards would be needed, the frame is dropped and a warning is logged. The shard index can never wrap `uint16`.
  - An empty payload without the discontinuity flag is also dropped.
- Each shard is sent with `connection->send_stream(shard)` inside `try/catch(...)`, and network errors are ignored, as the video encoder does. It calls `connection` directly rather than `session.send_stream()`, so the sender thread never touches `net_exception`, which is declared *after* `compositor` and destroyed *before* it.

### 3.3 Thread-safety and lifetime
- **Concurrent sends.** `wivrn_connection::send_stream` checks `std::atomic<bool> active`:
  - UDP: `UDP::send_raw` uses a `thread_local` `serialization_packet`, a `thread_local` encrypter and an atomic `iv_counter`, then a single `writev`.
  - TCP: `TCP::send_raw` takes the socket mutex.

  The depth sender thread can therefore send at the same time as the video encoder senders and the net thread. Datagrams are independent, so depth never blocks video shards.
- **In-place encryption.** Both UDP and TCP encrypt the referenced spans in place. The sink's `compressed_payload` is per-frame scratch memory owned by the sender thread, and each byte belongs to exactly one shard. The `const_cast` to `std::span<uint8_t>` is therefore safe; the video path does the same thing.
- **Shutdown order.**
  1. `~wivrn_session` first calls `compositor.disable_spacewarp_depth(true)`. That runs `~depth_capture`, which stops and joins `sender_thread` and waits on the semaphores.
  2. Only after that are the devices destroyed and `connection->shutdown()` called.
  3. Even without step 1, members are destroyed in reverse order: `compositor` (whose destructor resets `depth_cap`) is destroyed before `connection` and `headset_info`, which the sink uses.
- **Pinned capture.** `layer_commit()` may keep a `shared_ptr` to the capture during `waitSemaphores`. The sender thread could then be joined at the end of that `layer_commit()` instead. `connection` is still alive at that point.
- **Reconnect.** `wivrn_connection::reset()` replaces the `stream`/`control` sockets in place, and nothing guards a concurrent `send` (the compositor is never paused: `// FIXME: pause compositor`). This race already exists for the video encoder. For depth it is closed: `pause_session()` joins the depth sender before `reconnect()` calls `connection->reset()`. With forced capture only the sink is cleared, so a frame already being sent can still finish. This only affects debugging.
- **Locks.** `spacewarp_mutex` serializes the update, pause and teardown calls. The sink never takes `spacewarp_mutex` or `depth_mutex`, so joining the sender thread while holding `spacewarp_mutex` cannot deadlock.

---

## 4. Build verification

| Target | Command | Result |
|---|---|---|
| Server (`WIVRN_WERROR=ON`) | `cmake --build build-server` | **PASS**, exit 0. 44 TUs rebuilt after touching `wivrn_packets.h`, 0 WiVRn warnings or errors. One existing Monado warning appears at the LTO link of `wivrn-server`: `_deps/monado-src/src/xrt/drivers/solarxr/solarxr_device.c:266:13: warning: '__atomic_load_8' writing 8 bytes into a region of size 0 overflows the destination [-Wstringop-overflow=]`. It is in third-party Monado C code, outside `-Werror`, and unrelated to this change |
| Dashboard (`WIVRN_WERROR=OFF` in its cache) | `cmake --build build-dashboard` | **PASS**, exit 0. 44 TUs rebuilt, **0 warnings**, 0 errors. No dashboard changes needed |
| Linux client (`build-client`) | `cmake --build build-client` | **FAIL, expected; Wave 3B must fix it.** `client/scenes/stream_network.cpp`: `std::visit requires the visitor to have the same return type for all alternatives` / `no type named 'type' in std::invoke_result<scenes::stream&, wivrn::to_headset::spacewarp_data_shard&&>`. `scenes::stream` has no `operator()(to_headset::spacewarp_data_shard &&)`. No other client TU failed. `client/` was not modified (task rule) |
| Codec regression | `g++ … tests/test_spacewarp_codec.cpp common/spacewarp_codec.cpp -lz` | **PASS** (`ALL spacewarp_codec unit assertions PASSED!`) |

## 5. Unit test: `tests/test_spacewarp_sharding.cpp`

The flags are the ones the `test_spacewarp_codec` command uses, plus the three suppressions the root `CMakeLists.txt` applies to every WiVRn target. `wivrn_serialization.h` does not build under plain `-Wextra`: `-Wsign-compare` fires at line 100 and `-Wunused-parameter` at line 953. `smp.cpp` and `crypto.cpp` are linked because round-tripping a `from_headset::packets` variant instantiates the `crypto::bignum` traits.
```bash
g++ -std=c++23 -O2 -Wall -Wextra -Wpedantic -Wundef -Werror \
  -Wno-missing-field-initializers -Wno-unused-parameter -Wno-sign-compare \
  -Icommon -Iserver/driver -isystem external \
  tests/test_spacewarp_sharding.cpp common/smp.cpp common/crypto.cpp -lcrypto \
  -o /tmp/test_spacewarp_sharding && /tmp/test_spacewarp_sharding
```
Output (exit 0):
```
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
The tests cover:
- `headset_info_packet` round-trips with `space_warp` set, unset, and through the `from_headset::packets` variant;
- the shard round-trip, including all header fields, zero-copy `data_holder` retention, and a header-less shard after shard 0;
- the measured datagram size of 1412 B or less;
- splitting with out-of-order recombination;
- TCP single-shard mode;
- the 256-shard overflow guard, both at the limit and one byte over;
- rejection of an empty payload that has no discontinuity flag;
- the discontinuity-only marker;
- dimension clamping.

---

## 6. Handoff contract for Wave 3B (`client/`)

1. **Required to build at all:** add `void operator()(to_headset::spacewarp_data_shard &&);` to `scenes::stream` (`client/scenes/stream.h`, next to `operator()(to_headset::video_stream_data_shard &&)`). It is called on the network thread and must not block: hand the shard to `spacewarp_depth_receiver::push_shard()`. Keep the whole shard object, since `shard.data` owns the receive buffer that `payload` points into.
2. **Fill in `info.space_warp`** in `stream::create()`, using the `recommendedMotionVectorImageRectWidth/Height` from `XrSystemSpaceWarpPropertiesFB`, capped at 1024. Set it **only** when `XR_FB_space_warp` is actually enabled. Otherwise the server never streams depth, and the field is also checked on reconnect.
3. **Receiver validation:**
   - Every shard: `1 <= total_shards <= spacewarp_data_shard::max_shards`, `shard_idx < total_shards`, and `total_shards` must match the slot.
   - Ignore duplicate shards before counting them.
   - Shard 0 must have `header`. All other shards have `header == nullopt` and must not be required to carry one.
   - **Discontinuity-only:** `total_shards == 1`, `header->flags & spacewarp_flag_discontinuity`, `header->uncompressed_size == 0`, empty payload, and `width == height == 0`. Do not apply the size checks to it.
   - **Normal frames:**
     - `width` and `height` in `[spacewarp_min_depth_dim, spacewarp_max_depth_dim]`, which is `[16, 1024]` from the codec header. Native capture always sends even sizes of at least 64, but Stage 3 external IPC frames are not guaranteed to, so do not require them;
     - `precision_bits` in `[10, 16]`;
     - `uncompressed_size == 4u * width * height`;
     - `near_z` and `far_z` finite, `near_z > 0`, `far_z > near_z`;
     - `spacewarp_compression_supported(header->compression)`.
   - The server also sets `spacewarp_flag_discontinuity` on the **first real frame** after a change of depth source. That frame carries a full payload: decode it, and set `FRAME_SKIP_BIT` for it.
4. **Decode:** concatenate the payloads in `shard_idx` order, then call `wivrn::spacewarp_decode_depth(ctx, bytes, header->uncompressed_size, header->width, header->height, header->precision_bits, header->compression, /*expand_to_unorm16=*/true, pixels)`. The result is a planar `[Eye0][Eye1]` `R16_UNORM` buffer. Then de-quantize according to `header->depth_format` (§4.2 of the design doc).
5. **Matching:** `frame_idx` is the same value as `video_stream_data_shard::frame_idx` and `blit_handle->feedback.frame_index`. If no depth arrived, or it arrived late, video must not stall: fall back to the Stage 1 constant depth and set `FRAME_SKIP_BIT` (§6.2 of the design doc).
6. **Transport:** UDP shards are at most 1412 B and fit the existing 2048 B receive slot. In TCP-only mode a whole frame arrives as one shard, which can be larger than 1360 B.
7. Server and client must be built from the same `common/wivrn_packets.h` (`protocol_version 0xb04c9192c73e9108` at this checkpoint).

## 7. Not done / follow-ups
- `PROGRESS.md` and `99-verification-log.md` are owned by `verifier` and were not edited. The Wave 3 row should become `3A DONE / 3B READY`.
- Android `.cxx` builds were not run. They will fail for the same reason as the Linux client (item 6.1) until Wave 3B lands.
- On-device end-to-end testing waits for Wave 3B.
