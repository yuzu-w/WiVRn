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
#include "vk/allocation.h"
#include "wivrn_packets.h"
#include "xrt/xrt_defines.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <thread>
#include <vector>
#include <vulkan/vulkan_raii.hpp>

namespace wivrn
{

struct vk_bundle;

struct encoded_depth_frame
{
	uint64_t frame_idx = 0;
	uint16_t width = 0;
	uint16_t height = 0;
	std::array<float, 2> near_z{0.05f, 0.05f};
	std::array<float, 2> far_z{1000.0f, 1000.0f};
	uint32_t uncompressed_size = 0;
	spacewarp_depth_format depth_format = spacewarp_depth_format::d16_log_depth;
	spacewarp_compression compression = spacewarp_compression::zlib_med_bs;
	uint8_t precision_bits = spacewarp_default_precision_bits;
	uint8_t flags = 0;                           // bitmask of spacewarp_flags
	std::optional<to_headset::spacewarp_data_shard::app_delta_t> app_delta;
	std::array<std::optional<XrPosef>, 2> hands{};
	std::span<const to_headset::spacewarp_data_shard::overlay_t> overlays; // valid for the duration of the sink callback
	std::optional<to_headset::spacewarp_data_shard::residual_mv_t> residual_mv;
	std::span<const uint8_t> compressed_payload; // valid for the duration of the sink callback
	std::span<const uint16_t> codes;             // uncompressed planar stereo codes, same lifetime
};

struct residual_mv_cpu_input
{
	uint16_t width = 0;
	uint16_t height = 0;
	std::array<std::array<uint16_t, 4>, 2> bbox{};
	float max_abs_ndc = 2.0f;
	std::span<const int16_t> pixels;
};

using depth_sink_fn = std::function<void(const encoded_depth_frame &)>;

class depth_capture
{
public:
	static constexpr size_t num_slots = 3;

	struct native_depth_input
	{
		uint64_t frame_idx = 0;
		std::array<vk::ImageView, 2> depth_views{};
		std::array<xrt_rect, 2> rects{};
		std::array<float, 2> near_z{};
		std::array<float, 2> far_z{};
		std::array<float, 2> min_depth{0.0f, 0.0f};
		std::array<float, 2> max_depth{1.0f, 1.0f};
		bool flip_y = false;
		bool discontinuity = false;
		std::array<std::optional<XrPosef>, 2> hands{};
		std::vector<to_headset::spacewarp_data_shard::overlay_t> overlays;
	};

	depth_capture(vk_bundle & vk, uint16_t target_width, uint16_t target_height, depth_sink_fn sink = {});
	~depth_capture();

	depth_capture(const depth_capture &) = delete;
	depth_capture & operator=(const depth_capture &) = delete;

	void set_sink(depth_sink_fn sink);

	vk::Extent2D target_extent() const noexcept
	{
		return {target_width, target_height};
	}

	uint8_t precision_bits() const noexcept
	{
		return precision_bits_;
	}

	spacewarp_depth_format depth_format() const noexcept
	{
		return depth_format_;
	}

	spacewarp_compression compression() const noexcept
	{
		return compression_;
	}

	vk::Semaphore compute_semaphore() const noexcept
	{
		return *compute_sem;
	}

	// Submits async GPU downsample + DMA staging copy for a native OpenXR XRT_LAYER_PROJECTION_DEPTH layer.
	// Returns the timeline semaphore value on compute_semaphore() that compositor::layer_commit()
	// must wait on before returning to Monado (protecting the app's depth swapchain images).
	// Returns std::nullopt if no GPU work was submitted (slot busy or invalid metadata emitted discontinuity).
	std::optional<uint64_t> submit_native_depth(const native_depth_input & input);

	// Queues already-downsampled CPU stereo depth (from Stage 3 external_depth IPC) for async compression + sink delivery.
	// Never blocks compositor::layer_commit(); returns false if all readback slots are busy or inputs invalid.
	bool submit_cpu_depth(
	        uint64_t frame_idx,
	        uint16_t width,
	        uint16_t height,
	        const std::array<float, 2> & near_z,
	        const std::array<float, 2> & far_z,
	        spacewarp_depth_format format,
	        uint8_t precision_bits,
	        uint8_t flags,
	        std::span<const uint16_t> planar_stereo,
	        std::optional<to_headset::spacewarp_data_shard::app_delta_t> app_delta = std::nullopt,
	        const std::array<std::optional<XrPosef>, 2> & hands = {},
	        std::span<const to_headset::spacewarp_data_shard::overlay_t> overlays = {},
	        const residual_mv_cpu_input * residual_mv = nullptr);

	// Emits a zero-payload discontinuity notification for frame_idx so the headset asserts FRAME_SKIP_BIT.
	void submit_discontinuity(uint64_t frame_idx, uint8_t extra_flags = 0);

private:
	enum class slot_mode : uint8_t
	{
		gpu_readback,
		cpu_pixels,
		discontinuity_only,
	};

	struct readback_slot
	{
		vk::raii::CommandPool cmd_pool = nullptr;
		vk::raii::CommandBuffer cmd = nullptr;
		vk::DescriptorSet ds = nullptr;
		buffer_allocation gpu_out;
		buffer_allocation staging_buf;

		uint64_t copy_sem_value = 0;
		uint64_t frame_idx = 0;
		uint16_t width = 0;
		uint16_t height = 0;
		std::array<float, 2> near_z{};
		std::array<float, 2> far_z{};
		spacewarp_depth_format format = spacewarp_depth_format::d16_log_depth;
		uint8_t precision_bits = spacewarp_default_precision_bits;
		uint8_t flags = 0;
		std::optional<to_headset::spacewarp_data_shard::app_delta_t> app_delta;
		std::array<std::optional<XrPosef>, 2> hands{};
		std::vector<to_headset::spacewarp_data_shard::overlay_t> overlays;
		slot_mode mode = slot_mode::discontinuity_only;

		// Used for Stage 3 external CPU depth frames (size <= 2 * 512 * 512 uint16_t)
		std::vector<uint16_t> cpu_pixels;

		// Optional WVD1 v3 sparse dynamic avatar residual motion vectors
		bool has_residual_mv = false;
		uint16_t mv_width = 0;
		uint16_t mv_height = 0;
		std::array<std::array<uint16_t, 4>, 2> mv_bbox{};
		float mv_max_abs_ndc = 2.0f;
		std::vector<int16_t> mv_pixels;

		// 0 = idle, 1 = busy (owned by submitter or sender thread)
		std::atomic<uint8_t> busy{0};
	};

	vk_bundle & vk;
	uint16_t target_width = 384;
	uint16_t target_height = 384;
	uint8_t precision_bits_ = spacewarp_default_precision_bits;
	spacewarp_depth_format depth_format_ = spacewarp_depth_format::d16_log_depth;
	spacewarp_compression compression_ = spacewarp_default_compression();
	bool nearest_only_ = false;

	vk::raii::Sampler sampler;
	vk::raii::DescriptorSetLayout ds_layout;
	vk::raii::PipelineLayout pipeline_layout;
	vk::raii::Pipeline pipeline;
	vk::raii::DescriptorPool ds_pool;

	vk::raii::Semaphore compute_sem;
	vk::raii::Semaphore copy_sem;
	uint64_t sem_seq = 0;

	std::array<readback_slot, num_slots> slots;
	size_t next_slot = 0;

	std::mutex sink_mutex;
	depth_sink_fn sink_;

	std::mutex queue_mutex;
	std::condition_variable queue_cv;
	std::deque<size_t> pending_slots;
	std::jthread sender_thread;

	std::optional<size_t> try_acquire_slot();
	void enqueue_slot(size_t slot_idx);
	void sender_loop(std::stop_token stop);
};

} // namespace wivrn
