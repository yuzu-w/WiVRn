/*
 * WiVRn VR streaming
 * Copyright (C) 2026  Patrick Nicolas <patricknicolas@laposte.net>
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

// Copyright 2019-2024, Collabora, Ltd.
// Copyright 2025-2026, NVIDIA CORPORATION.

#pragma once

#include "util/comp_base.h"
#include "util/u_logging.h"

#include "depth_capture.h"
#include "driver/external_depth.h"
#include "driver/spacewarp_app_delta.h"
#include <condition_variable>
#include <deque>
#include "encoder/encoder_settings.h"
#include "foveation.h"
#include "layer_squasher.h"
#include "pacer.h"
#include "flow_sender.h"
#include "residual_flow.h"
#include "utils/wivrn_vk_bundle.h"

#include "main/comp_compositor.h"

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

namespace wivrn
{

class wivrn_session;
class video_encoder;

class compositor : public comp_base
{
public:
	struct image
	{
		std::atomic<bool> busy = false;
		image_allocation image;
		vk::raii::ImageView view_y;
		vk::raii::ImageView view_cbcr;
		to_headset::video_stream_data_shard::view_info_t view_info{};
		uint64_t frame_index;
	};

private:
	struct timings
	{
		std::array<float, 50> values{};
		int index = 0;
		u_var_timing var{
		        .values = {
		                .data = values.data(),
		                .index_ptr = &index,
		                .length = int(values.size()),
		        },
		        .range = 1000,
		        .dynamic_rescale = true,
		        .unit = "µs",
		};

		void add(float us);
	};

	const u_logging_level log_level;
	timings squasher_times;
	timings foveation_times;
	wivrn_session & session;
	vk_bundle vk;
	vk::raii::CommandPool cmd_pool;
	vk::raii::QueryPool query_pool;

	std::array<encoder_settings, 3> settings;

	std::array<image, 2> images;
	vk::raii::CommandBuffer cmd;
	vk::raii::Semaphore sem;
	uint64_t sem_value = 0;

	std::atomic<float> requested_refresh_rate;
	std::atomic<float> frame_rate;
	wivrn::pacer pacer;

	layer_squasher squasher;
	wivrn::foveation foveation;

	enum class depth_source_kind : uint8_t
	{
		none,
		native_openxr,
		external_ipc,
	};
	mutable std::mutex depth_mutex;
	std::shared_ptr<depth_capture> depth_cap;
	std::shared_ptr<external_depth_receiver> external_depth;
	external_depth_receiver::acquired_frame ext_depth_scratch;
	depth_source_kind last_depth_source = depth_source_kind::none;

	// External depth paired by application frame: Monado reports the predicted display time of
	// each application frame (published to the producer, which echoes it), layer_commit queues
	// the frame and ext_depth_work submits the depth with that time when it lands.
	std::mutex app_frame_mutex; // guards app_frame_target, taken in Monado's xrWaitFrame path
	external_depth_receiver * app_frame_target = nullptr;
	static void on_app_frame_predicted(void * self, int64_t frame_id, int64_t predicted_display_time_ns);
	void set_app_frame_target(); // with depth_mutex held, after external_depth changed
	void clear_app_frame_target();
	struct ext_depth_request
	{
		int64_t app_display_time_ns;
		uint64_t frame_id;
		int64_t commit_ns;
		std::array<XrPosef, 2> eye_pose{};
		std::array<std::optional<XrPosef>, 2> hands{};
		std::vector<to_headset::spacewarp_data_shard::overlay_t> overlays;
	};
	std::mutex ext_req_mutex;
	std::condition_variable_any ext_req_cv;
	std::deque<ext_depth_request> ext_requests;
	external_depth_receiver::acquired_frame ext_pair_scratch;
	spacewarp_app_delta_tracker ext_app_delta;
	struct
	{
		uint32_t ok = 0;
		uint32_t first = 0;
		uint32_t no_pose = 0;
		uint32_t mismatch = 0;
		uint32_t teleport = 0;
		uint32_t other_rej = 0;
		float last_scale = 1.0f;
		int64_t last_log_ns = 0;
	} ext_delta_diag;
	void submit_external_depth_locked(
	        uint64_t frame_id,
	        const std::array<XrPosef, 2> & eye_pose,
	        const std::array<std::optional<XrPosef>, 2> & hands,
	        std::span<const to_headset::spacewarp_data_shard::overlay_t> overlays,
	        const external_depth_receiver::acquired_frame & frame);
	std::jthread ext_depth_thread;
	void ext_depth_work(std::stop_token stop);
	uint64_t last_compositor_frame_id = 0;
	bool force_depth_capture = false;

	// Stage 4b.1: FFX optical flow on the eye images (WIVRN_RESIDUAL_FLOW=1: when fps_divider > 1, 2: always)
	std::unique_ptr<residual_flow> flow;
	bool flow_failed = false;
	bool flow_last_fast_path = false;
	// Stage 4b.2: residual motion sent to the headset; outlives depth_cap (its sink taps the depth)
	std::shared_ptr<flow_sender> flow_tx;
	depth_sink_fn wrap_depth_sink(depth_sink_fn sink);

	std::array<std::unique_ptr<video_encoder>, 3> encoders;

#ifdef __cpp_lib_atomic_lock_free_type_aliases
	using status_type = std::atomic_signed_lock_free;
#else
	using status_type = std::atomic_int8_t;
#endif
	status_type encode_request{-1}; // id of the image to encode
	std::jthread encoder_thread;

	struct
	{
		comp_frame waited{.id = -1};
		comp_frame rendering{.id = -1};
	} frame;

	xrt_result_t begin_session(const xrt_begin_session_info * info)
	{
		return XRT_SUCCESS;
	};
	xrt_result_t end_session()
	{
		return XRT_SUCCESS;
	};

	xrt_result_t predict_frame(int64_t * out_frame_id,
	                           int64_t * out_wake_time_ns,
	                           int64_t * out_predicted_gpu_time_ns,
	                           int64_t * out_predicted_display_time_ns,
	                           int64_t * out_predicted_display_period_ns);

	xrt_result_t mark_frame(int64_t frame_id,
	                        xrt_compositor_frame_point point,
	                        int64_t when_ns);

	xrt_result_t begin_frame(int64_t frame_id)
	{
		return XRT_SUCCESS;
	}
	xrt_result_t discard_frame(int64_t frame_id)
	{
		return XRT_SUCCESS;
	};

	xrt_result_t layer_commit(xrt_graphics_sync_handle_t sync_handle);

	xrt_result_t get_display_refresh_rate(float * out_display_refresh_rate_hz);

public:
	xrt_result_t request_display_refresh_rate(float display_refresh_rate_hz);

	static xrt_result_t get_view_config(xrt_compositor_native *,
	                                    xrt_view_type view_type,
	                                    xrt_view_config * out_view_config);

private:
	void destroy()
	{
		// do nothing, actually owned by wivrn_session object
	}

	int acquire_image();

	void encoder_work(std::stop_token);

	void send_video_stream_description();

public:
	using base_t = xrt_compositor;
	compositor(wivrn_session &);
	~compositor();

	xrt_system_compositor_info sys_info() const;

	int64_t get_frame_duration() const
	{
		return pacer.get_frame_duration();
	}

	float get_requested_refresh_rate() const
	{
		return requested_refresh_rate;
	}

	float get_framerate() const
	{
		return frame_rate;
	}
	void set_framerate(float hz);

	void set_bitrate(uint32_t);
	void update_foveation(const from_headset::foveation &);
	void update_eye_positions(const from_headset::tracking &);
	void set_external_gaze(const xrt_quat &);

	// Configures/enables SpaceWarp depth capture & optional Stage 3 external depth IPC sidecar.
	void configure_spacewarp_depth(uint16_t width, uint16_t height, depth_sink_fn sink = {});
	void set_depth_sink(depth_sink_fn sink);
	// Stops SpaceWarp depth capture and joins its sender thread (outside depth_mutex).
	// When WIVRN_FORCE_DEPTH_CAPTURE=1 the capture is kept for profiling and only the sink is cleared,
	// unless even_if_forced is set (session teardown).
	void disable_spacewarp_depth(bool even_if_forced = false);
	bool depth_capture_forced() const
	{
		return force_depth_capture;
	}
	bool has_depth_capture() const
	{
		std::lock_guard lock(depth_mutex);
		return depth_cap != nullptr;
	}

	void resume();

	void on_feedback(const from_headset::feedback &, const clock_offset &);
};

} // namespace wivrn
