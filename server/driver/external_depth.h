/*
 * WiVRn VR streaming
 * Copyright (C) 2026  WiVRn contributors
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#pragma once

#include "spacewarp_codec.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace wivrn
{

namespace ext_depth_ipc
{

inline constexpr uint32_t kShmMagic = 0x31445657u; // "WVD1"
inline constexpr uint32_t kShmVersion = 3u;
inline constexpr uint32_t kNumSlots = 4u;
inline constexpr uint32_t kMaxDim = 512u;
inline constexpr uint32_t kMaxPixels = kMaxDim * kMaxDim * 2u;    // 524,288 uint16_t = 1,048,576 B
inline constexpr uint32_t kMaxMvSamples = kMaxDim * kMaxDim * 2u; // 524,288 pixels * 2 int16_t = 2,097,152 B

inline constexpr uint32_t kUdpMagic = 0x50445657u; // "WVDP"
inline constexpr uint16_t kUdpVersion = 1u;
inline constexpr uint32_t kMvAbsoluteXY = 1u << 0; // server capability and per-slot selection

enum slot_flags : uint32_t
{
	slot_flag_valid = 1u << 0,
	slot_flag_reversed_z = 1u << 1,
	slot_flag_infinite_far = 1u << 2,
	slot_flag_discontinuity = 1u << 3,
	slot_flag_stereo_spi = 1u << 4,
	// producer_timestamp_ns holds the echoed server_control_t::app_display_time_ns read when
	// the frame was submitted: the depth belongs to the application frame with that predicted
	// display time (xrt_layer_data::timestamp of its projection layer)
	slot_flag_app_display_time = 1u << 5,
	slot_flag_camera_pose = 1u << 6,      // view_matrix[0..1] valid
	slot_flag_detected_clip_z = 1u << 7,  // detected_near_z / detected_far_z valid
	slot_flag_has_residual_mv = 1u << 8,  // mv_bbox / mv_pixels residual avatar MV valid (WVD1 v3)
};

enum pose_flags : uint32_t
{
	pose_flag_verified_by_vp = 1u << 0,
	pose_flag_left_handed_world = 1u << 1,
	pose_flag_viewport_split = 1u << 2,
	pose_flag_oblique_proj = 1u << 3,
};

// Server -> Producer control block (64 bytes, written ONLY by WiVRn server)
struct alignas(64) server_control_t
{
	uint32_t magic;
	uint32_t version;
	uint32_t total_size;
	uint32_t server_active;
	uint16_t requested_width;
	uint16_t requested_height;
	uint8_t requested_format;
	uint8_t requested_precision;
	uint8_t active_fps_divider;
	uint8_t reserved0;
	uint64_t server_frame_id;
	int64_t server_monotonic_ns;
	uint32_t server_pid;
	uint32_t reserved1;
	// Predicted display time (CLOCK_MONOTONIC ns) of the application's newest frame, written
	// when xrWaitFrame returns it. Producers echo it (slot_flag_app_display_time).
	int64_t app_display_time_ns;
	uint32_t mv_capabilities; // legacy servers leave this zero
	uint32_t reserved2;
};
static_assert(sizeof(server_control_t) == 64);
static_assert(offsetof(server_control_t, mv_capabilities) == 56);

// Producer -> Server directory block (64 bytes, written ONLY by producer)
struct alignas(64) producer_header_t
{
	uint32_t producer_magic;
	uint32_t producer_version;
	uint32_t latest_slot; // diagnostic mirror of latest_frame_seq % kNumSlots
	uint32_t reserved0;
	uint64_t latest_frame_seq; // authoritative commit word (monotonic >= 1)
	uint64_t producer_pid;
	uint32_t reserved1[8];
};
static_assert(sizeof(producer_header_t) == 64);

// Per-slot metadata header (256 bytes, v3; offsets 0..183 are byte-identical to v2)
struct alignas(64) depth_slot_header_t
{
	uint32_t state_seq; // seqlock: ODD = writer busy, EVEN (>0) = stable snapshot
	uint32_t flags;     // bitmask of slot_flags
	uint64_t frame_seq;
	int64_t producer_timestamp_ns;
	uint64_t echoed_server_frame;
	uint16_t width;
	uint16_t height;
	uint8_t depth_format;   // wivrn::spacewarp_depth_format
	uint8_t precision_bits; // 10..16
	uint16_t reserved0;
	float near_z[2];
	float far_z[2];
	uint32_t payload_bytes; // 2 * width * height * sizeof(uint16_t)
	uint32_t reserved1;

	// Row-major 3x4 World-to-View rigid matrix per eye: x_view = R * x_world + t
	// (view space +X right, +Y up, -Z forward; det(R) may be -1 for Unity LH world)
	float view_matrix[2][12]; // 64..159  (96 B)
	uint32_t pose_flags;      // 160..163 (4 B)
	float ipd_world;          // 164..167 (4 B) |p_R - p_L| in world units
	float detected_near_z[2]; // 168..175 (8 B)
	float detected_far_z[2];  // 176..183 (8 B); 0 when slot_flag_infinite_far is set

	// WVD1 v3: sparse per-eye dynamic avatar residual motion vectors (offsets 184..255)
	uint32_t mv_flags;         // 184..187 (4 B): kMvAbsoluteXY or 0 for residual
	uint32_t mv_payload_bytes; // 188..191 (4 B): valid bytes written in mv_pixels
	uint16_t mv_bbox[2][4];    // 192..207 (16 B): per-eye half-open [x0, y0, x1, y1], empty = {0,0,0,0}
	uint16_t mv_width;         // 208..209 (2 B): MV grid width per eye (<= kMaxDim)
	uint16_t mv_height;        // 210..211 (2 B): MV grid height per eye (<= kMaxDim)
	float mv_max_abs_ndc;      // 212..215 (4 B): quantization full scale (e.g. 2.0f)
	uint32_t mv_avatar_draws;  // 216..219 (4 B): diagnostic replayed avatar draws
	uint32_t mv_skipped_draws; // 220..223 (4 B): diagnostic skipped avatar draws
	uint32_t reserved3[8];     // 224..255 (32 B): zero-padded to 256 bytes
};
static_assert(sizeof(depth_slot_header_t) == 256);
static_assert(offsetof(depth_slot_header_t, view_matrix) == 64);
static_assert(offsetof(depth_slot_header_t, pose_flags) == 160);
static_assert(offsetof(depth_slot_header_t, ipd_world) == 164);
static_assert(offsetof(depth_slot_header_t, detected_near_z) == 168);
static_assert(offsetof(depth_slot_header_t, detected_far_z) == 176);
static_assert(offsetof(depth_slot_header_t, mv_flags) == 184);
static_assert(offsetof(depth_slot_header_t, mv_payload_bytes) == 188);
static_assert(offsetof(depth_slot_header_t, mv_bbox) == 192);
static_assert(offsetof(depth_slot_header_t, mv_width) == 208);
static_assert(offsetof(depth_slot_header_t, mv_height) == 210);
static_assert(offsetof(depth_slot_header_t, mv_max_abs_ndc) == 212);
static_assert(offsetof(depth_slot_header_t, mv_avatar_draws) == 216);
static_assert(offsetof(depth_slot_header_t, mv_skipped_draws) == 220);

struct alignas(64) depth_slot_t
{
	depth_slot_header_t hdr;
	// Planar stereo quantized depth: Eye 0 [0..W*H), Eye 1 [W*H..2*W*H)
	uint16_t pixels[kMaxPixels];
	// Tightly packed per-eye-bbox residual NDC motion vectors (interleaved int16_t dx, dy):
	// Eye 0 occupies [0 .. bw0*bh0*2), Eye 1 immediately follows at [bw0*bh0*2 .. (bw0*bh0+bw1*bh1)*2).
	// Sentinel: (0,0) = static/non-avatar, (-32768,-32768) = zero-residual avatar pixel.
	int16_t mv_pixels[kMaxMvSamples * 2u];
};
static_assert(offsetof(depth_slot_t, pixels) == 256);
static_assert(offsetof(depth_slot_t, mv_pixels) == 256 + kMaxPixels * sizeof(uint16_t));
static_assert(sizeof(depth_slot_t) == 3145984);

struct external_depth_shm
{
	server_control_t server;
	producer_header_t producer;
	depth_slot_t slots[kNumSlots];
};
static_assert(sizeof(external_depth_shm) == 12584064);

struct udp_notify_packet
{
	uint32_t magic;
	uint16_t version;
	uint16_t slot_idx;
	uint64_t frame_seq;
	int64_t producer_timestamp_ns;
};
static_assert(sizeof(udp_notify_packet) == 24);

} // namespace ext_depth_ipc

// Lock-free shared-memory ring receiver (+ optional loopback UDP ping listener)
// for external depth producers such as patched Proton/Wine DXVK or mock tools.
class external_depth_receiver
{
public:
	struct config
	{
		std::string shm_path = "/dev/shm/wivrn_ext_depth";
		int udp_port = 9022; // loopback 127.0.0.1 only; 0 = SHM-only
		std::chrono::milliseconds max_frame_age{35};
		std::chrono::milliseconds timeout{200};
		uint16_t requested_width = 384;
		uint16_t requested_height = 384;
		spacewarp_depth_format requested_format = spacewarp_depth_format::d16_log_depth;
		uint8_t requested_precision = spacewarp_default_precision_bits;
	};

	struct acquired_frame
	{
		uint64_t producer_frame_seq = 0;
		uint16_t width = 0;
		uint16_t height = 0;
		std::array<float, 2> near_z{};
		std::array<float, 2> far_z{};
		spacewarp_depth_format depth_format = spacewarp_depth_format::d16_log_depth;
		uint8_t precision_bits = spacewarp_default_precision_bits;
		uint8_t flags = 0; // wivrn::spacewarp_flags bitmask
		bool discontinuity_only = false;
		bool has_camera_pose = false;
		std::array<std::array<float, 12>, 2> view_matrix{};
		uint32_t pose_flags = 0;
		float ipd_world = 0.0f;
		bool has_detected_clip_z = false;
		std::array<float, 2> detected_near_z{};
		std::array<float, 2> detected_far_z{};
		std::vector<uint16_t> pixels;
		// WVD1 v3 sparse dynamic avatar residual motion vectors
		bool has_residual_mv = false;
		uint16_t mv_width = 0;
		uint16_t mv_height = 0;
		float mv_max_abs_ndc = 2.0f;
		std::array<std::array<uint16_t, 4>, 2> mv_bbox{};
		std::vector<int16_t> mv_pixels;
	};

	enum class acquire_status : uint8_t
	{
		ok,
		no_producer,
		no_new_frame,
		stale_or_torn,
		timed_out,
	};

	explicit external_depth_receiver(const config & cfg);
	~external_depth_receiver();

	external_depth_receiver(const external_depth_receiver &) = delete;
	external_depth_receiver & operator=(const external_depth_receiver &) = delete;

	bool is_ready() const noexcept
	{
		return shm != nullptr;
	}

	bool is_producer_active() const noexcept
	{
		return producer_active;
	}

	void update_server_state(uint64_t server_frame_id, int64_t monotonic_ns, uint8_t fps_divider) noexcept;

	// Application frame pairing (slot_flag_app_display_time producers)
	// Publishes the predicted display time of the application's new frame. Lock free, any thread.
	void publish_app_frame(int64_t predicted_display_time_ns) noexcept;

	// True once the producer tagged a frame with the application display time
	bool tags_app_frames() const noexcept
	{
		return tagged_seen.load(std::memory_order_relaxed);
	}

	// Non-blocking: copies the depth of the application frame with this predicted display
	// time. no_new_frame: not there yet; stale_or_torn with overwritten: the producer already
	// published newer frames and this one is gone (or was never captured).
	acquire_status match_app_frame(int64_t app_display_time_ns, int64_t now_ns, acquired_frame & out, bool & overwritten);

	enum class pairing_outcome : uint8_t
	{
		matched,
		late,        // not there before the deadline
		overwritten, // newer frames there, not this one
		other,
	};
	void record_pairing(pairing_outcome outcome, int64_t delay_ns) noexcept;

	// Non-blocking lock-free read of the newest unconsumed frame from the SHM ring.
	acquire_status try_acquire_frame(int64_t now_ns, uint64_t prev_server_frame_id, acquired_frame & out);

	// Acquires the newest unconsumed frame, waiting up to max_wait if an external
	// producer is active and the current frame has not landed yet. Wakes immediately
	// on incoming WVDP UDP pings (or polls SHM every 250 us in SHM-only mode).
	// Returns immediately with zero wait when no external producer is active.
	acquire_status wait_and_try_acquire_frame(
	        uint64_t prev_server_frame_id,
	        std::chrono::microseconds max_wait,
	        acquired_frame & out);

	// Diagnostics counters (for tests & logging)
	uint64_t frames_accepted() const noexcept
	{
		return accepted_count;
	}
	uint64_t frames_rejected() const noexcept
	{
		return rejected_count;
	}

	// Event-driven wakeup for external pairing workers (safe to call without holding compositor depth_mutex)
	uint64_t notify_generation() noexcept;
	void wait_for_notify(uint64_t seen_gen, std::chrono::microseconds max_wait) noexcept;
	void cancel_waits() noexcept;

private:
	config cfg;
	int shm_fd = -1;
	ext_depth_ipc::external_depth_shm * shm = nullptr;

	int udp_fd = -1;

	struct alignas(64) slot_rx_stamp
	{
		std::atomic<uint64_t> frame_seq{0};
		std::atomic<int64_t> monotonic_ns{0};
	};
	std::array<slot_rx_stamp, ext_depth_ipc::kNumSlots> slot_rx{};

	std::mutex udp_cv_mutex;
	std::condition_variable udp_cv;
	uint64_t udp_notify_gen = 0;
	bool udp_stopping = false;

	std::jthread udp_thread;

	uint64_t last_consumed_seq = 0;
	uint64_t last_producer_pid = 0;
	int64_t last_valid_rx_ns = 0;
	bool producer_active = false;
	bool force_discontinuity_next = false;
	uint64_t accepted_count = 0;
	std::atomic<bool> tagged_seen{false};

	// Checks the producer header (restart, sequence reset); returns false with st set when no
	// frame can be read
	bool check_producer(int64_t now_ns, uint64_t & latest_seq, acquire_status & st);
	// Validates the slot snapshot, copies it into out and updates the consumer state
	acquire_status copy_slot(uint32_t s, uint32_t s1, const ext_depth_ipc::depth_slot_header_t & hdr, int64_t now_ns, acquired_frame & out);
	acquire_status check_timeout(int64_t now_ns);
	acquire_status reject_frame(int64_t now_ns);

	// Application frame pairing diagnostics: delay of matched frames from the commit
	// (buckets < 1, < 2.5, < 5, < 10, >= 10 ms), late, overwritten
	std::array<std::atomic<uint32_t>, 5> diag_pair_delay{};
	std::atomic<uint32_t> diag_pair_late{0};
	std::atomic<uint32_t> diag_pair_overwritten{0};
	std::atomic<uint32_t> diag_pair_other{0};
	std::atomic<uint32_t> diag_app_frames{0};

	// Diagnostics, logged every 5 s by the UDP thread:
	// lag = prev_server_frame_id - echoed_server_frame of each accepted frame
	// (bucket 0: < 0, 1..5: lag 0..4, 6: >= 5), and how waits for a new frame ended.
	std::array<std::atomic<uint32_t>, 7> diag_lag{};
	std::atomic<uint32_t> diag_wait_immediate{0};
	std::atomic<uint32_t> diag_wait_ok{0};
	std::atomic<uint32_t> diag_wait_missed{0};
	std::atomic<uint64_t> diag_wait_ok_us{0};
	std::atomic<uint32_t> diag_mv_frames{0};
	std::atomic<uint32_t> diag_mv_draws{0};
	std::atomic<uint32_t> diag_mv_skipped{0};
	uint64_t rejected_count = 0;

	void run_udp(std::stop_token stop);
};

} // namespace wivrn
