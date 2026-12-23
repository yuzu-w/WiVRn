// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "depth_capture.h"
#include "flow_ncnn.h"
#include "flow_residual.h"
#include "flow_sender.h"

namespace wivrn::flow
{
// Stage 2A/2B capture, inference, residual analysis, and optional independent flow sender.
// No wait on inference/encoding from either the video or depth producer.
class capture
{
	struct impl;
	std::unique_ptr<impl> state;

public:
	explicit capture(vk_bundle & vk, const char * model);
	~capture();
	struct counters
	{
		uint64_t analyzed = 0;
		uint64_t dropped = 0;        // dropped_slot + dropped_infer + dropped_post
		uint64_t dropped_slot = 0;   // no writable RGB slot in record()
		uint64_t dropped_infer = 0;  // pending RGB pair replaced before inference
		uint64_t dropped_post = 0;   // pending post job replaced before post-processing
		uint64_t history_skip = 0;   // skipped before inference (epoch/id/layout/gap)
		uint64_t rejected = 0;       // rejected after inference (matches() failed or epoch changed)
		uint64_t no_depth = 0;       // depth cache timeout
		uint64_t over_budget = 0;    // total exceeds the captured application frame period
	};
	struct percentiles
	{
		float p50 = 0, p95 = 0, p99 = 0;
	};
	struct summary_stats
	{
		bool pipelined = true;
		double elapsed_s = 0;
		uint64_t pairs = 0;
		counters counts{};
		percentiles publish{}, queue{}, copy{}, stereo{}, post_queue{}, depth_wait{}, post{}, total{};
	};
	counters statistics() const;
	summary_stats summary() const;
	sender::stats tx_statistics() const;
	void set_sink(flow_sink_fn sink);
	void reset();
	depth_sink_fn observe(depth_sink_fn sink);
	bool record(vk::raii::CommandBuffer & cmd, frame info, const std::array<vk::ImageView, 2> & src, const std::array<xrt_rect, 2> & rect, bool flip_y, float app_fps, uint32_t fps_divider);
	void complete(float capture_us);
};
} // namespace wivrn::flow
