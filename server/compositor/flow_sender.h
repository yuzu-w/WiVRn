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

// Stage 4b.2: turns residual_flow results into spacewarp_flow_shard payloads.
// Runs on the residual_flow worker thread.

#pragma once

#include "driver/spacewarp_sharding.h"
#include "flow_residual.h"
#include "residual_flow.h"
#include "spacewarp_flow_codec.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace wivrn
{

struct encoded_depth_frame;

class flow_sender
{
public:
	// Called on the residual_flow worker thread; the payload span is valid during the call only
	using send_fn = std::function<void(const encoded_flow_frame &)>;

	explicit flow_sender(send_fn send);

	// Depth sink tap (depth sender thread)
	void on_depth(const encoded_depth_frame & frame);

	// residual_flow result callback (residual_flow worker thread)
	void on_result(const residual_flow::result & res);

	// Forget pending depth frames (depth source change, reconnect)
	void reset();

	// Depth frames are only kept while the optical flow runs
	void set_active(bool value)
	{
		active = value;
	}

private:
	std::atomic<bool> active = false;
	send_fn send;
	flow_depth_cache depth_cache;
	flow_residual_params params;
	size_t max_bytes;
	bool send_enabled;
	bool overlay_mask = true;

	spacewarp_flow_codec codec;
	std::vector<int8_t> raw;
	std::vector<uint8_t> compressed;

	struct
	{
		uint32_t results = 0;
		uint32_t sent = 0;
		uint32_t empty = 0;
		uint32_t warmup = 0;
		uint32_t scene_change = 0;
		uint32_t no_depth = 0;
		uint32_t over_budget = 0;
		double nonzero = 0;
		double mean_px = 0;
		size_t bytes = 0;
		size_t max_bytes = 0;
		double cpu_us = 0;
		size_t overlay_cells = 0;
		size_t verified = 0, unverified = 0;
		size_t coarser = 0; // frames sent with a coarser step to fit the budget
		size_t cells = 0;
		double max_cpu_us = 0;
		int64_t start_ns = 0;
	} st;

	void log_stats();
};

} // namespace wivrn
