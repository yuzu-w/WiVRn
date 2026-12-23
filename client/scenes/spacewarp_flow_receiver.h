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

// Stage 2B: reassembles to_headset::spacewarp_flow_shard packets and decodes
// them off the network thread, tracking on-time readiness and late-arrival margin.

#pragma once

#include "spacewarp_flow_codec.h"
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

struct decoded_flow_frame
{
	std::chrono::steady_clock::time_point ready_at{};
	uint64_t frame_idx = 0;
	uint64_t prev_frame_idx = 0;
	uint16_t width = 0; // per eye grid
	uint16_t height = 0;
	uint16_t luma_width = 0;
	uint16_t luma_height = 0;
	std::array<float, 2> ndc_step{};
	uint32_t compressed_bytes = 0;
	// int8 [eye][height][width][x, y], see spacewarp_flow_codec.h
	std::vector<int8_t> data;
};

class spacewarp_flow_receiver
{
public:
	using shard_t = to_headset::spacewarp_flow_shard;

	static constexpr size_t assembly_slot_count = 4;
	static constexpr size_t ring_size = 8;
	static constexpr size_t max_pending = 2;
	static constexpr size_t missed_ring_size = 16;
	static constexpr size_t max_late_samples = 4096;
	static constexpr uint64_t max_frame_age = 3;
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
		uint64_t frames_decoded = 0;
		uint64_t frames_failed = 0;
		uint64_t frames_evicted = 0;
		uint64_t frames_dropped = 0;
		uint64_t frames_late_match = 0;
		uint64_t frames_late_mismatch = 0;
		uint64_t compressed_bytes = 0;
		uint64_t decode_time_ns = 0;
	};

	explicit spacewarp_flow_receiver(threading mode = threading::worker);
	~spacewarp_flow_receiver();
	spacewarp_flow_receiver(const spacewarp_flow_receiver &) = delete;
	spacewarp_flow_receiver & operator=(const spacewarp_flow_receiver &) = delete;

	// Network thread
	void push_shard(shard_t && shard);

	// Render thread, never blocks on decoding
	std::shared_ptr<const decoded_flow_frame> lookup(uint64_t frame_idx) const;

	// Render thread: records a missed query so late arrivals are measured on the same steady clock.
	// If frame_idx already landed between lookup() and this call, records the late sample immediately.
	void record_missed_query(uint64_t frame_idx,
	                         uint64_t expected_prev_frame_idx,
	                         std::chrono::steady_clock::time_point query_time);

	// Drains accumulated late-arrival latencies (microseconds) for the current log window.
	std::vector<uint32_t> take_late_samples();

	bool active(std::chrono::steady_clock::duration timeout) const;
	stats get_stats() const;
	void reset();
	void flush();

private:
	struct assembly_slot
	{
		bool used = false;
		uint64_t frame_idx = 0;
		uint16_t received = 0;
		std::vector<std::optional<shard_t>> shards;
	};
	struct job
	{
		uint64_t frame_idx = 0;
		uint64_t gen = 0;
		std::vector<std::optional<shard_t>> shards;
	};
	struct missed_entry
	{
		bool used = false;
		uint64_t frame_idx = 0;
		uint64_t expected_prev_frame_idx = 0;
		std::chrono::steady_clock::time_point query_time{};
	};

	void worker_main();
	void decode(job & j);
	void record_late_locked(const decoded_flow_frame & frame,
	                        uint64_t expected_prev_frame_idx,
	                        std::chrono::steady_clock::time_point query_time);

	threading mode_;
	std::atomic<uint64_t> reset_gen_{0};
	std::atomic<int64_t> last_shard_ns_{0};

	std::mutex assembly_mutex;
	std::array<assembly_slot, assembly_slot_count> slots;
	uint64_t newest_seen = 0;

	std::mutex queue_mutex;
	std::condition_variable queue_cv;
	std::condition_variable idle_cv;
	std::deque<job> queue;
	bool active_decode = false;
	bool stopping = false;

	spacewarp_flow_codec codec;
	std::vector<uint8_t> compressed;

	mutable std::mutex ring_mutex;
	std::array<std::shared_ptr<const decoded_flow_frame>, ring_size> ring;
	size_t ring_pos = 0;
	std::array<missed_entry, missed_ring_size> missed;
	size_t missed_pos = 0;
	std::vector<uint32_t> late_samples_us;

	struct
	{
		std::atomic<uint64_t> shards_received{0};
		std::atomic<uint64_t> shards_duplicate{0};
		std::atomic<uint64_t> shards_invalid{0};
		std::atomic<uint64_t> shards_stale{0};
		std::atomic<uint64_t> frames_decoded{0};
		std::atomic<uint64_t> frames_failed{0};
		std::atomic<uint64_t> frames_evicted{0};
		std::atomic<uint64_t> frames_dropped{0};
		std::atomic<uint64_t> frames_late_match{0};
		std::atomic<uint64_t> frames_late_mismatch{0};
		std::atomic<uint64_t> compressed_bytes{0};
		std::atomic<uint64_t> decode_time_ns{0};
	} counters;

	std::thread worker; // last: started after everything else
};

} // namespace wivrn
