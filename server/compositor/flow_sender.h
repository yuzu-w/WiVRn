// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "driver/spacewarp_sharding.h"
#include "flow_residual.h"
#include "spacewarp_flow_codec.h"

#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

namespace wivrn::flow
{

using flow_sink_fn = std::function<void(const encoded_flow_frame &)>;

// Stage 2B residual optical flow encoder & sender.
// Runs on the Stage 2 post-processing thread; never blocks video or depth paths.
class sender
{
public:
	struct stats
	{
		bool enabled = false;
		uint64_t frames_in = 0;
		uint64_t sent = 0;
		uint64_t empty = 0;
		uint64_t timed_out = 0;
		uint64_t over_budget = 0;
		uint64_t coarser = 0;
		uint64_t encode_failed = 0;
		uint64_t total_bytes = 0;
		size_t max_bytes = 0;
		double encode_ms_sum = 0.0;
		double nonzero_pct_sum = 0.0;
	};

	sender();

	bool send_enabled() const noexcept
	{
		return enabled_;
	}
	int grid_div() const noexcept
	{
		return qparams_.grid_div;
	}
	float step_px() const noexcept
	{
		return qparams_.step_px;
	}
	size_t max_budget_bytes() const noexcept
	{
		return max_bytes_;
	}
	float max_age_ms() const noexcept
	{
		return max_age_ms_;
	}

	void set_sink(flow_sink_fn sink);

	// Returns true when an encoded frame was handed to the sink.
	bool submit(uint64_t frame_idx, uint64_t prev_frame_idx, int model_size, std::span<const sample> stereo_samples, float age_ms);

	stats get_stats() const;
	void log_window(double elapsed_s);
	void log_summary(double elapsed_s) const;

private:
	bool enabled_ = false;
	quantize_params qparams_{};
	size_t max_bytes_ = 64 * 1024;
	float max_age_ms_ = 40.f;

	std::mutex sink_mutex_;
	flow_sink_fn sink_;

	spacewarp_flow_codec codec_;
	std::vector<int8_t> raw_;
	std::vector<uint8_t> compressed_;

	mutable std::mutex stats_mutex_;
	stats window_{};
	stats total_{};
};

} // namespace wivrn::flow
