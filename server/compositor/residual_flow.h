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

// Stage 4b (docs/spacewarp/11-stage4b-residual-optical-flow-design.md): server-side optical flow
// of the eye images with the FidelityFX FSR3 optical flow passes (vendored HLSL, compiled with
// glslang). 4b.1 only computes the flow, reads it back and optionally dumps it; nothing is sent.
//
// Flow convention: for each 8x8 luma block of frame N, `v` (int16 x,y, luma pixels) is the offset
// to the matching block in the previous processed frame: pos_prev = pos_cur + v. The headset MV
// convention (cur_ndc - prev_ndc) is therefore -v * 2 / luma_size.

#pragma once

#include "flow_residual.h"
#include "vk/allocation.h"
#include "xrt/xrt_defines.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>
#include <vulkan/vulkan_raii.hpp>

namespace wivrn
{

struct vk_bundle;

class residual_flow
{
public:
	static constexpr uint32_t num_levels = 7; // FFX OpticalFlowMaxPyramidLevels
	static constexpr uint32_t block_size = 8;

	struct result
	{
		uint64_t frame_idx = 0;
		uint64_t prev_frame_idx = 0; // 0 when there is no previous frame (reset)
		uint32_t luma_width = 0;     // valid luma area, per eye
		uint32_t luma_height = 0;
		uint32_t width = 0; // flow grid, per eye
		uint32_t height = 0;
		std::array<const int16_t *, 2> flow{}; // [height][width][2], valid during the callback only
		// Block reliability from shaders/flow_structure.comp, [height][width], valid during the callback only
		std::array<const uint32_t *, 2> projection{};
		// Views of frame_idx and prev_frame_idx, as sent to the headset
		std::array<flow_pose, 2> pose{}, prev_pose{};
		std::array<flow_fov, 2> fov{}, prev_fov{};
		// Quad / cylinder layers over the application in this frame
		std::vector<flow_overlay> overlays;
		// FFX frame index: the flow is zero for the first frames after a reset
		uint32_t frames_since_reset = 0;
		// The flow and luma of this frame were dumped (WIVRN_FLOW_DUMP)
		bool dumped = false;
		// Luma mip dump_mip of this frame and of the previous one, [eye] (residual verification,
		// WIVRN_FLOW_VERIFY), valid during the callback; nullptr if not read back
		std::array<const uint8_t *, 2> cur_luma{}, prev_luma{};
		uint32_t luma_mip_width = 0, luma_mip_height = 0;
		std::array<uint32_t, 2> scd_history{}; // FFX scene change history bits (bit0 = this frame)
		std::array<float, 2> scd_value{};
		float luma_gpu_us = 0;
		float flow_gpu_us = 0;
	};
	using result_fn = std::function<void(const result &)>;

	// luma_width/height: size of the luma image the flow runs on (per eye), normally the src_rect
	// extent (full resolution).
	residual_flow(vk_bundle & vk, uint32_t luma_width, uint32_t luma_height);
	~residual_flow();

	residual_flow(const residual_flow &) = delete;
	residual_flow & operator=(const residual_flow &) = delete;

	uint32_t luma_width() const
	{
		return luma_w;
	}
	uint32_t luma_height() const
	{
		return luma_h;
	}

	void set_result_callback(result_fn fn);

	// WIVRN_FLOW_DUMP directory (empty when not dumping) and a .npy writer for related dumps
	static const std::filesystem::path & dump_dir();
	// Luma read back every frame for the residual verification (WIVRN_FLOW_VERIFY, default 1)
	static bool verify_luma();
	// Mip of the luma read back (dumps, verification)
	static constexpr uint32_t dump_mip = 2;
	static void write_npy(const std::filesystem::path & path, const char * descr, const std::vector<size_t> & shape, const void * data, size_t bytes);

	// Records the luma extraction into the compositor's main command buffer. Must be called
	// while `src` is in eShaderReadOnlyOptimal (same requirement as foveation::foveate).
	// Returns false if the frame is skipped (previous flow still running); then submit() must
	// not be called for this frame.
	bool record_luma(vk::raii::CommandBuffer & cmd,
	                 uint64_t frame_idx,
	                 const std::array<vk::ImageView, 2> & src,
	                 const std::array<xrt_rect, 2> & src_rect,
	                 bool flip_y,
	                 const std::array<flow_pose, 2> & pose,
	                 const std::array<flow_fov, 2> & fov,
	                 std::vector<flow_overlay> overlays = {});

	// Submits the optical flow passes and readback to vk.queue, waiting for `wait_value` on
	// `wait_sem` (the main command buffer that recorded the luma). Never blocks.
	void submit(vk::Semaphore wait_sem, uint64_t wait_value);

	// Forget the previous frame: the next frame is treated as a scene change.
	void reset()
	{
		need_reset = true;
	}

private:
	struct level_size
	{
		uint32_t w, h;
	};
	struct view_holder
	{
		vk::raii::ImageView view = nullptr;
		vk::ImageView operator*() const
		{
			return *view;
		}
	};

	vk_bundle & vk;
	const uint32_t luma_w;
	const uint32_t luma_h;
	const uint32_t image_w; // padded to 64
	const uint32_t image_h;
	std::array<level_size, num_levels> flow_size{};

	// Pipelines
	vk::raii::Sampler sampler = nullptr;
	vk::raii::DescriptorSetLayout luma_ds_layout = nullptr;
	vk::raii::PipelineLayout luma_layout = nullptr;
	vk::raii::Pipeline luma_pipeline = nullptr;

	vk::raii::DescriptorSetLayout ffx_ds_layout = nullptr;
	vk::raii::PipelineLayout ffx_layout = nullptr;
	enum pass
	{
		pass_pyramid,
		pass_scd_histogram,
		pass_scd_divergence,
		pass_search,
		pass_filter,
		pass_scale,
		pass_count,
	};
	std::array<vk::raii::Pipeline, pass_count> pipelines{nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};

	vk::raii::DescriptorPool ds_pool = nullptr;
	vk::DescriptorSet luma_ds = nullptr;

	// Block reliability pass (shaders/flow_structure.comp), one set per parity
	vk::raii::DescriptorSetLayout structure_ds_layout = nullptr;
	vk::raii::PipelineLayout structure_layout = nullptr;
	vk::raii::Pipeline structure_pipeline = nullptr;
	vk::raii::DescriptorPool structure_ds_pool = nullptr;
	std::array<vk::DescriptorSet, 2> structure_ds{};

	// Resources
	// luma[parity][eye], R8_UINT, num_levels mips, padded size
	std::array<std::array<image_allocation, 2>, 2> luma;
	std::array<std::array<std::array<view_holder, num_levels>, 2>, 2> luma_views;
	// flow[set][eye][level], R16G16_SINT; FFX's opticalFlow1/opticalFlow2
	std::array<std::array<std::array<image_allocation, num_levels>, 2>, 2> flow;
	std::array<std::array<std::array<view_holder, num_levels>, 2>, 2> flow_views;
	// scene change detection, per eye
	struct scd_resources
	{
		image_allocation histogram, previous_histogram, temp, output;
		vk::raii::ImageView histogram_view = nullptr, previous_histogram_view = nullptr, temp_view = nullptr, output_view = nullptr;
	};
	std::array<scd_resources, 2> scd;

	buffer_allocation constants; // cbOF per level, dynamic offsets
	vk::DeviceSize constants_stride = 0;

	// Descriptor sets per (parity, eye)
	struct pass_sets
	{
		vk::DescriptorSet pyramid, scd_histogram, scd_divergence;
		std::array<vk::DescriptorSet, num_levels> search, filter, scale;
	};
	std::array<std::array<pass_sets, 2>, 2> sets;

	// Readback
	struct readback
	{
		buffer_allocation buffer;
		buffer_allocation luma_dump; // luma mip 2 of [cur, prev][eye]: dumps and residual verification
		bool has_luma = false;       // copied this frame
		bool has_luma_dump = false;
		uint64_t sem_value = 0;
		result res;
	};
	uint32_t dumps_requested = 0;
	vk::DeviceSize flow_bytes_per_eye = 0;
	vk::DeviceSize scd_offset = 0;
	vk::DeviceSize projection_offset = 0;
	vk::DeviceSize projection_bytes_per_eye = 0;
	std::array<readback, 2> readbacks;
	std::array<std::atomic<bool>, 2> readback_busy{};

	vk::raii::CommandPool cmd_pool = nullptr;
	vk::raii::CommandBuffer cmd = nullptr;
	vk::raii::Semaphore sem = nullptr;
	uint64_t sem_value = 0;
	vk::raii::QueryPool query_pool = nullptr;
	float timestamp_period = 1;

	// Frame state (compositor thread)
	uint32_t parity = 0;
	uint32_t frame_counter = 0; // FFX frameIndex
	bool need_reset = true;
	bool pending = false; // record_luma succeeded, submit() expected
	uint64_t pending_frame = 0;
	uint64_t last_frame = 0;
	std::array<flow_pose, 2> pending_pose{}, last_pose{};
	std::array<flow_fov, 2> pending_fov{}, last_fov{};
	std::vector<flow_overlay> pending_overlays;

	// Worker thread
	std::mutex mutex;
	std::condition_variable_any cv;
	std::deque<size_t> queue;
	result_fn callback;
	std::jthread worker;

	void init_resources();
	void init_descriptor_sets();
	void init_structure_pass();
	void initial_clear();
	void worker_loop(std::stop_token);
};

} // namespace wivrn
