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
#include "wivrn_packets.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace wivrn
{

// One decoded stereo depth frame, or a discontinuity-only marker (valid == false)
struct decoded_depth_frame
{
	std::chrono::steady_clock::time_point ready_at{};
	uint64_t frame_idx = 0;
	uint16_t width = 0;  // per eye
	uint16_t height = 0; // per eye
	std::array<float, 2> near_z{0.05f, 0.05f};
	std::array<float, 2> far_z{1000.0f, 1000.0f};
	spacewarp_depth_format depth_format = spacewarp_depth_format::d16_log_depth;
	uint8_t precision_bits = 0;
	uint8_t flags = 0; // spacewarp_flags bitmask

	// true: pixels holds a decoded depth map; false: discontinuity-only marker
	bool valid = false;

	// Optional 6DoF app_space_delta_pose relative to app_delta->prev_frame_idx
	std::optional<to_headset::spacewarp_data_shard::app_delta_t> app_delta;

	// Left (0) and right (1) controller grip poses in OpenXR world space at this frame's display time
	std::array<std::optional<XrPosef>, 2> hands{};

	// Active quad/cylinder overlays composited on top of the projection layer (submission order)
	std::vector<to_headset::spacewarp_data_shard::overlay_t> overlays;

	// Planar stereo full-range 16-bit codes ready for a VK_FORMAT_R16_* 2-layer upload:
	// Eye 0 [0, W*H), Eye 1 [W*H, 2*W*H)
	std::vector<uint16_t> pixels;

	// Optional sparse avatar NDC motion. flags selects absolute XY or legacy residual.
	// Packed tightly by mv_bbox[0] then mv_bbox[1], interleaved int16_t (dx, dy).
	// Sentinel: (0,0) = static/non-avatar, (-32768,-32768) = valid zero vector.
	bool has_residual_mv = false;
	uint16_t mv_width = 0;
	uint16_t mv_height = 0;
	std::array<std::array<uint16_t, 4>, 2> mv_bbox{};
	float mv_max_abs_ndc = 2.0f;
	std::vector<int16_t> mv_pixels;

	bool discontinuity() const
	{
		return (flags & spacewarp_flag_discontinuity) != 0;
	}
};

// Reassembles to_headset::spacewarp_data_shard packets, decodes them off the network
// thread and publishes them in a small ring keyed by frame_idx.
// See docs/spacewarp/02-stage2-server-protocol-design.md §6.1.
//
// Threading:
// - push_shard() is called from the network thread, it never decompresses (worker mode)
// - lookup() is called from the render thread, it only takes a short mutex
class spacewarp_depth_receiver
{
public:
	using shard_t = to_headset::spacewarp_data_shard;

	static constexpr size_t assembly_slot_count = 4;
	static constexpr size_t decoded_ring_size = 8;
	static constexpr size_t max_pending_decodes = 2;
	static constexpr size_t frame_pool_size = decoded_ring_size + max_pending_decodes + 2;
	// Shards for frames older than newest_seen - max_frame_age are dropped
	static constexpr uint64_t max_frame_age = 3;
	// A frame_idx jump backwards larger than this is treated as a new stream
	static constexpr uint64_t reset_backward_jump = 1024;

	enum class threading
	{
		worker,        // decode on an internal thread (production)
		inline_decode, // decode synchronously inside push_shard (unit tests)
	};

	struct stats
	{
		uint64_t shards_received = 0;
		uint64_t shards_duplicate = 0;
		uint64_t shards_invalid = 0;
		uint64_t shards_stale = 0;
		uint64_t frames_completed = 0;
		uint64_t frames_decoded = 0;
		uint64_t frames_discontinuity = 0;
		uint64_t frames_rejected = 0;
		uint64_t frames_decode_failed = 0;
		uint64_t frames_evicted_incomplete = 0;
		uint64_t frames_dropped_queue = 0;
		uint64_t decode_time_ns = 0;
	};

	explicit spacewarp_depth_receiver(threading mode = threading::worker);
	~spacewarp_depth_receiver();

	spacewarp_depth_receiver(const spacewarp_depth_receiver &) = delete;
	spacewarp_depth_receiver & operator=(const spacewarp_depth_receiver &) = delete;

	// Network thread. Takes the whole shard: shard.data owns the bytes shard.payload points to.
	void push_shard(shard_t && shard);

	// Render thread, never blocks on decoding. Returns nullptr if frame_idx is not available.
	std::shared_ptr<const decoded_depth_frame> lookup(uint64_t frame_idx) const;

	// Whether a valid shard was received within the given duration
	bool active(std::chrono::steady_clock::duration timeout) const;

	stats get_stats() const;

	// Drop all partial and decoded frames
	void reset();

	// Wait until all queued frames are decoded (tests / diagnostics only)
	void flush();

private:
	struct assembly_slot
	{
		bool used = false;
		uint64_t frame_idx = 0;
		uint16_t total_shards = 0;
		uint16_t received_count = 0;
		std::vector<std::optional<shard_t>> shards;
	};

	struct decode_job
	{
		uint64_t frame_idx = 0;
		shard_t::header_t header{};
		std::vector<std::optional<shard_t>> shards;
	};

	enum class header_kind
	{
		invalid,
		normal,
		discontinuity_only,
	};
	static header_kind classify_header(const shard_t & shard0);

	// All called with assembly_mutex held
	bool is_finished(uint64_t frame_idx) const;
	void mark_finished(uint64_t frame_idx);
	assembly_slot * find_or_allocate_slot(uint64_t frame_idx, uint16_t total_shards);
	void clear_slot(assembly_slot & slot);
	void reset_assembly_locked();

	void enqueue(decode_job && job);
	void decode(decode_job & job);
	void publish(std::shared_ptr<decoded_depth_frame> frame);
	std::shared_ptr<decoded_depth_frame> acquire_pool_frame();
	void worker_main();

	const threading mode;

	// Reassembly state (network thread, + reset())
	std::mutex assembly_mutex;
	std::array<assembly_slot, assembly_slot_count> slots;
	std::optional<uint64_t> newest_seen;
	std::array<std::optional<uint64_t>, 16> finished_frames{};
	size_t finished_pos = 0;

	// Decode queue
	std::mutex queue_mutex;
	std::condition_variable queue_cv;
	std::condition_variable idle_cv;
	std::deque<decode_job> queue;
	bool busy = false;
	bool stopping = false;

	// Decoder-only state (worker thread, or caller thread in inline mode)
	std::mutex decode_mutex;
	spacewarp_codec_context codec;
	std::vector<uint8_t> compressed_scratch;
	std::array<std::shared_ptr<decoded_depth_frame>, frame_pool_size> pool;

	// Published frames
	mutable std::mutex ring_mutex;
	std::array<std::shared_ptr<const decoded_depth_frame>, decoded_ring_size> ring;

	std::atomic<int64_t> last_rx_ns{0};

	struct atomic_stats
	{
		std::atomic<uint64_t> shards_received{0};
		std::atomic<uint64_t> shards_duplicate{0};
		std::atomic<uint64_t> shards_invalid{0};
		std::atomic<uint64_t> shards_stale{0};
		std::atomic<uint64_t> frames_completed{0};
		std::atomic<uint64_t> frames_decoded{0};
		std::atomic<uint64_t> frames_discontinuity{0};
		std::atomic<uint64_t> frames_rejected{0};
		std::atomic<uint64_t> frames_decode_failed{0};
		std::atomic<uint64_t> frames_evicted_incomplete{0};
		std::atomic<uint64_t> frames_dropped_queue{0};
		std::atomic<uint64_t> decode_time_ns{0};
	} counters;

	std::thread worker; // last member: started after everything else is constructed
};

} // namespace wivrn
