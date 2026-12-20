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

#include "spacewarp_depth_receiver.h"
#include "spacewarp_flow_receiver.h"
#include "vk/allocation.h"
#include "xr/swapchain.h"
#include <array>
#include <cstdint>
#include <memory>
#include <vector>
#include <vulkan/vulkan_raii.hpp>
#include <openxr/openxr.h>

namespace xr
{
class instance;
class session;
class system;
} // namespace xr

class stream_spacewarp
{
public:
	static constexpr uint32_t view_count = 2;

	enum class depth_encoding : uint32_t
	{
		constant_meters = 0,    // Stage 1: constant depth plane (depth_input.const_depth_m)
		d16_log_depth = 1,      // Stage 2: R16_UNORM 2-layer log-quantized depth
		d16_unorm_standard = 2, // Stage 2: R16_UNORM 2-layer standard-Z [0, 1] depth
	};

	struct depth_input
	{
		depth_encoding mode = depth_encoding::constant_meters;
		std::array<float, view_count> near_z{0.05f, 0.05f};
		std::array<float, view_count> far_z{1000.0f, 1000.0f};
		float min_depth = 0.0f;
		float max_depth = 1.0f;
		float const_depth_m = 2.0f;
		bool discontinuity = false;

		// Stage 2 decoded real depth (must be valid when mode != constant_meters).
		// Only read during record(): the pixels are copied to a staging buffer there.
		const wivrn::decoded_depth_frame * frame = nullptr;
	};

	struct frame_input
	{
		uint64_t frame_index = 0;
		bool eye_frames_match = true;
		bool repeated_frame = false;
		XrTime predicted_display_time = 0;
		XrDuration predicted_display_period = 0;
		uint32_t fps_divider = 2;
		float height_offset = 0.0f;
		bool cropped = false;
		bool use_alpha = false;
		bool external_discontinuity = false; // recenter / swapchain recreation

		std::array<XrPosef, view_count> pose{};
		std::array<XrFovf, view_count> fov{};
		XrPosef app_space_delta_pose{
		        .orientation = {0.0f, 0.0f, 0.0f, 1.0f},
		        .position = {0.0f, 0.0f, 0.0f},
		};
		depth_input depth{};

		// Stage 4b.2 residual motion of this frame (may be nullptr). Only read during record().
		const wivrn::decoded_flow_frame * flow = nullptr;
	};

	// What record() did with frame_input::flow
	enum class flow_status
	{
		not_applicable, // no real depth or synthesis skipped this frame
		used,
		missing,  // no residual for this frame
		mismatch, // the residual is relative to another previous frame
		off,      // debug.wivrn.spacewarp_residual = 0
	};
	flow_status last_flow_status() const
	{
		return last_flow_status_;
	}

	// Move-only RAII swapchain acquire/release guard:
	// prevents swapchain leaks on partial acquire failure or mid-frame exceptions.
	class acquired_frame
	{
		friend class stream_spacewarp;

		stream_spacewarp * owner = nullptr;
		int mv_index_ = -1;
		int depth_index_ = -1;
		bool mv_acquired_ = false;
		bool depth_acquired_ = false;

	public:
		acquired_frame() = default;
		acquired_frame(const acquired_frame &) = delete;
		acquired_frame & operator=(const acquired_frame &) = delete;
		acquired_frame(acquired_frame && other) noexcept;
		acquired_frame & operator=(acquired_frame && other) noexcept;
		~acquired_frame();

		int mv_index() const { return mv_index_; }
		int depth_index() const { return depth_index_; }
		void release();
	};

	stream_spacewarp(
	        xr::instance & instance,
	        xr::system & system,
	        xr::session & session,
	        vk::raii::Device & device,
	        vk::raii::PhysicalDevice & physical_device);
	~stream_spacewarp();

	stream_spacewarp(const stream_spacewarp &) = delete;
	stream_spacewarp & operator=(const stream_spacewarp &) = delete;

	XrExtent2Di extent() const { return mv_extent; }
	vk::Format mv_format() const { return mv_format_; }
	vk::Format depth_format() const { return depth_format_; }
	bool live_enabled() const { return live_enabled_; }
	bool force_const_depth() const { return live_force_const_depth_; }
	bool real_depth_available() const { return depth_path_available_; }

	// Per-frame Stage 2 depth source selection (02-stage2-server-protocol-design.md §6.2):
	// - debug.wivrn.spacewarp_force_const_depth=1 or no real-depth pipeline: Stage 1 constant depth
	// - decoded frame: real depth (discontinuity flag from the server is honoured)
	// - discontinuity-only marker: constant depth + discontinuity
	// - missing/late frame while the depth stream is active: constant depth + discontinuity
	// - no depth stream: constant depth
	depth_input select_depth(const wivrn::decoded_depth_frame * frame, bool depth_stream_active) const;

	// Call unconditionally once per rendered frame before checking live_enabled()
	void poll_live_properties();
	void reset_history();

	// Acquire & wait both swapchains with partial-failure rollback.
	// Only call inside render_frame == true when submitting SpaceWarp.
	acquired_frame acquire();

	// Record the real-depth upload (if any) and the single-pass per-eye MV + Depth render passes,
	// and return OpenXR view info array. Must be called outside of any render pass.
	std::array<XrCompositionLayerSpaceWarpInfoFB, view_count> record(
	        vk::raii::CommandBuffer & cmd,
	        const acquired_frame & acquired,
	        const frame_input & input);

private:
	struct history_state
	{
		bool valid = false;
		uint64_t frame_index = 0;
		XrTime display_time = 0;
		float height_offset = 0.0f;
		bool cropped = false;
		bool use_alpha = false;
		depth_encoding depth_mode = depth_encoding::constant_meters;
		std::array<XrPosef, view_count> pose{};
		std::array<XrFovf, view_count> fov{};
		std::array<float, view_count> near_z{0.05f, 0.05f};
		std::array<float, view_count> far_z{1000.0f, 1000.0f};
	};

	vk::raii::Device & device;
	XrExtent2Di mv_extent{};
	vk::Format mv_format_ = vk::Format::eUndefined;
	vk::Format depth_format_ = vk::Format::eUndefined;

	// Uploaded real depth map: 2-layer R16_UINT image + persistently mapped staging buffer.
	// Double-buffered: stream.cpp waits on its fence before recording, so the slot
	// being overwritten is never read by in-flight GPU work.
	struct depth_upload_slot
	{
		buffer_allocation staging;
		image_allocation image;
		vk::raii::ImageView view = nullptr;
		uint16_t width = 0;
		uint16_t height = 0;
		bool shader_readable = false;    // layout is eShaderReadOnlyOptimal
		uint64_t frame_idx = 0;          // content, valid if has_content
		const void * frame_ptr = nullptr; // identity of the uploaded decoded frame
		bool has_content = false;
		bool pending_copy = false;       // staging holds data not yet copied to the image
	};
	static constexpr size_t depth_upload_slot_count = 2;

	// Stage 4b.2 residual motion: 2-layer R8G8_SNORM image, same double buffering as the depth
	struct flow_upload_slot
	{
		buffer_allocation staging;
		image_allocation image;
		vk::raii::ImageView view = nullptr;
		uint16_t width = 0;
		uint16_t height = 0;
		bool pending_copy = false;
	};
	static constexpr size_t flow_upload_slot_count = 2;

	// Destruction order (reverse): framebuffers -> image_views -> depth uploads -> pipelines -> layouts -> renderpass -> swapchains
	xr::swapchain mv_swapchain;
	xr::swapchain depth_swapchain;
	vk::raii::RenderPass renderpass = nullptr;
	vk::raii::PipelineLayout pipeline_layout = nullptr;
	vk::raii::Pipeline pipeline_const = nullptr;
	vk::raii::DescriptorSetLayout depth_ds_layout = nullptr;
	vk::raii::PipelineLayout pipeline_layout_depth = nullptr;
	vk::raii::Pipeline pipeline_depth = nullptr;
	vk::raii::Sampler depth_rx_sampler = nullptr;
	std::array<depth_upload_slot, depth_upload_slot_count> depth_slots;
	size_t depth_slot_next = 0;
	vk::raii::Sampler flow_sampler = nullptr;
	std::array<flow_upload_slot, flow_upload_slot_count> flow_slots;
	size_t flow_slot_next = 0;
	// 1x1 zero residual bound when there is none (the descriptor must be valid)
	flow_upload_slot flow_dummy;
	bool flow_dummy_ready = false;
	flow_status last_flow_status_ = flow_status::not_applicable;
	bool depth_path_available_ = false;
	std::vector<vk::raii::ImageView> mv_image_views;
	std::vector<vk::raii::ImageView> depth_image_views;
	std::vector<vk::raii::Framebuffer> framebuffers;

	history_state history{};

	// Live calibration cache (initialized from hmd_traits, refreshed ~1 Hz on Android)
	bool live_enabled_ = true;
	uint32_t live_mv_flip_ = 0;
	float live_const_depth_m_ = 2.0f;
	float live_near_z_ = 0.05f;
	float live_far_z_ = 1000.0f;
	bool live_force_skip_ = false;
	bool live_force_const_depth_ = false;
	// debug.wivrn.spacewarp_min_depth_m: real depth floor for SpaceWarp
	static constexpr float default_min_depth_m = 0.1f;
	float live_min_depth_m_ = default_min_depth_m;
	// debug.wivrn.spacewarp_depth_scale: multiplies decoded real depth (diagnostics)
	float live_depth_scale_ = 1.0f;
	// debug.wivrn.spacewarp_residual: apply the Stage 4b.2 residual motion (default on)
	bool live_residual_ = true;
	// debug.wivrn.spacewarp_residual_scale: multiplies the residual (diagnostics)
	float live_residual_scale_ = 1.0f;
	uint32_t prop_poll_counter_ = 0;

	vk::Framebuffer get_framebuffer(int mv_idx, int depth_idx, uint32_t view);
	// Selects and (re)allocates an upload slot for frame, CPU side only (may throw, records nothing)
	depth_upload_slot & prepare_depth_slot(const wivrn::decoded_depth_frame & frame);
	// Records the staging -> image copy and layout transitions (outside any render pass)
	void record_depth_upload(vk::raii::CommandBuffer & cmd, depth_upload_slot & slot, const wivrn::decoded_depth_frame & frame);
	// Allocates the slot if needed and fills its staging buffer (CPU side only, may throw)
	flow_upload_slot & prepare_flow_slot(const wivrn::decoded_flow_frame & frame);
	void allocate_flow_slot(flow_upload_slot & slot, uint16_t width, uint16_t height);
	// Records the staging -> image copy (or the dummy clear) and layout transitions
	void record_flow_upload(vk::raii::CommandBuffer & cmd, flow_upload_slot & slot, bool clear);
};
