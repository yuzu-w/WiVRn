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

// Stage 4b.2: reassembles to_headset::spacewarp_flow_shard packets and decodes them off the
// network thread (docs/spacewarp/11-stage4b-residual-optical-flow-design.md §5).

#pragma once

#include "spacewarp_flow_codec.h"
#include "wivrn_packets.h"

#include <array>
#include <atomic>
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
	uint64_t frame_idx = 0;
	uint64_t prev_frame_idx = 0;
	uint16_t width = 0; // per eye grid
	uint16_t height = 0;
	uint16_t luma_width = 0;
	uint16_t luma_height = 0;
	std::array<float, 2> ndc_step{};
	// int8 [eye][height][width][x, y], see spacewarp_flow_codec.h
	std::vector<int8_t> data;
};

class spacewarp_flow_receiver
{
public:
	using shard_t = to_headset::spacewarp_flow_shard;

	static constexpr size_t assembly_slot_count = 4;
	static constexpr size_t ring_size = 4;
	static constexpr size_t max_pending = 2;

	struct stats
	{
		uint64_t shards = 0;
		uint64_t shards_invalid = 0;
		uint64_t frames_decoded = 0;
		uint64_t frames_failed = 0;
		uint64_t frames_evicted = 0;
		uint64_t frames_dropped = 0;
		uint64_t decode_time_ns = 0;
	};

	spacewarp_flow_receiver();
	~spacewarp_flow_receiver();
	spacewarp_flow_receiver(const spacewarp_flow_receiver &) = delete;
	spacewarp_flow_receiver & operator=(const spacewarp_flow_receiver &) = delete;

	// Network thread
	void push_shard(shard_t && shard);

	// Render thread, never blocks on decoding
	std::shared_ptr<const decoded_flow_frame> lookup(uint64_t frame_idx) const;

	stats get_stats() const;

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
		std::vector<std::optional<shard_t>> shards;
	};

	void worker_main();
	void decode(job & j);

	std::mutex assembly_mutex;
	std::array<assembly_slot, assembly_slot_count> slots;
	uint64_t newest_seen = 0;

	std::mutex queue_mutex;
	std::condition_variable queue_cv;
	std::deque<job> queue;
	bool stopping = false;

	spacewarp_flow_codec codec;
	std::vector<uint8_t> compressed;

	mutable std::mutex ring_mutex;
	std::array<std::shared_ptr<const decoded_flow_frame>, ring_size> ring;
	size_t ring_pos = 0;

	struct
	{
		std::atomic<uint64_t> shards{0};
		std::atomic<uint64_t> shards_invalid{0};
		std::atomic<uint64_t> frames_decoded{0};
		std::atomic<uint64_t> frames_failed{0};
		std::atomic<uint64_t> frames_evicted{0};
		std::atomic<uint64_t> frames_dropped{0};
		std::atomic<uint64_t> decode_time_ns{0};
	} counters;

	std::thread worker; // last: started after everything else
};

} // namespace wivrn
