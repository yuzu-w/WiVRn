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

#include "compositor.h"

// Monado includes
#include "driver/xrt_cast.h"
#include "main/comp_frame.h"
#include "util/comp_render_helpers.h"
#include "util/comp_vulkan.h"
#include "util/u_debug.h"
#include "util/u_handles.h"
#include "util/u_time.h"
#include "vk/vk_helpers.h"
#include "multi/comp_multi_interface.h"

#include "driver/configuration.h"
#include "driver/wivrn_session.h"
#include "encoder/video_encoder.h"
#include "inplace_vector.hpp"
#include "utils/method.h"
#include "utils/wivrn_trace.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

#include "xrt/xrt_config_build.h" // IWYU pragma: keep
#ifdef XRT_FEATURE_RENDERDOC
#include "renderdoc_app.h"

static auto renderdoc()
{
	auto x = []() {
		RENDERDOC_API_1_5_0 * rdoc_api = nullptr;
		const char * env = std::getenv("ENABLE_VULKAN_RENDERDOC_CAPTURE");
		if (not env or env != std::string_view("1"))
			return rdoc_api;
		void * mod = dlopen("librenderdoc.so", RTLD_NOW | RTLD_NOLOAD);
		if (mod)
		{
			pRENDERDOC_GetAPI RENDERDOC_GetAPI = (pRENDERDOC_GetAPI)dlsym(mod, "RENDERDOC_GetAPI");
			XRT_MAYBE_UNUSED int ret = RENDERDOC_GetAPI(eRENDERDOC_API_Version_1_5_0, (void **)&rdoc_api);
			assert(ret == 1);
		}
		return rdoc_api;
	};
	static auto res = x();
	return res;
}
#endif

DEBUG_GET_ONCE_LOG_OPTION(log, "XRT_COMPOSITOR_LOG", U_LOGGING_INFO)

namespace details
{
template <auto Method, typename Result, typename... Args>
struct method_trait<Method, Result (wivrn::compositor::*)(Args...)>
{
	static Result magic(xrt_compositor * arg, Args... args)
	{
		return std::invoke(
		        Method,
		        static_cast<wivrn::compositor *>(reinterpret_cast<struct comp_base *>(arg)),
		        args...);
	}
};

} // namespace details

namespace
{
const comp_swapchain_image & get_layer_image(const comp_layer & layer, uint32_t swapchain_index, uint32_t image_index)
{
	return reinterpret_cast<struct comp_swapchain *>(comp_layer_get_swapchain(&layer, swapchain_index))->images[image_index];
}

const comp_swapchain_image & get_layer_depth_image(const comp_layer & layer, uint32_t swapchain_index, uint32_t image_index)
{
	return reinterpret_cast<struct comp_swapchain *>(comp_layer_get_depth_swapchain(&layer, swapchain_index))->images[image_index];
}

bool approx_equal_fov(const XrFovf & a, const xrt_fov & b)
{
	constexpr float eps = 1e-4f;
	return std::abs(a.angleLeft - b.angle_left) <= eps and
	       std::abs(a.angleRight - b.angle_right) <= eps and
	       std::abs(a.angleUp - b.angle_up) <= eps and
	       std::abs(a.angleDown - b.angle_down) <= eps;
}

bool approx_equal_pose(const XrPosef & a, const xrt_pose & b)
{
	constexpr float pos_eps = 1e-4f;
	constexpr float rot_eps = 1e-4f;
	const float dot = std::abs(
	        a.orientation.x * b.orientation.x +
	        a.orientation.y * b.orientation.y +
	        a.orientation.z * b.orientation.z +
	        a.orientation.w * b.orientation.w);
	return std::abs(a.position.x - b.position.x) <= pos_eps and
	       std::abs(a.position.y - b.position.y) <= pos_eps and
	       std::abs(a.position.z - b.position.z) <= pos_eps and
	       dot >= 1.0f - rot_eps;
}

std::optional<wivrn::depth_capture::native_depth_input> extract_native_depth(
        const comp_layer & layer,
        uint64_t frame_idx)
{
	wivrn::depth_capture::native_depth_input out{};
	out.frame_idx = frame_idx;
	out.flip_y = layer.data.flip_y;
	for (uint32_t view = 0; view < 2; ++view)
	{
		const auto & dvd = layer.data.depth.d[view];
		out.depth_views[view] = get_image_view(
		        &get_layer_depth_image(layer, view, dvd.sub.image_index),
		        layer.data.flags,
		        dvd.sub.array_index);
		out.rects[view] = dvd.sub.rect;
		out.near_z[view] = dvd.near_z;
		out.far_z[view] = dvd.far_z;
		out.min_depth[view] = dvd.min_depth;
		out.max_depth[view] = dvd.max_depth;
	}
	return out;
}

std::array<vk::Format, 3> image_formats(int bit_depth)
{
	switch (bit_depth)
	{
		case 8:
			return {
			        vk::Format::eR8Unorm,
			        vk::Format::eR8G8Unorm,
			        vk::Format::eG8B8R82Plane420Unorm,
			};
		case 10:
			return {
			        vk::Format::eR16Unorm,
			        vk::Format::eR16G16Unorm,
			        vk::Format::eG10X6B10X6R10X62Plane420Unorm3Pack16,
			};
	}
	throw std::runtime_error(std::format("Unsupported bit depth {}", bit_depth));
}

std::array<wivrn::compositor::image, 2> make_images(wivrn::vk_bundle & vk, vk::CommandPool command_pool, std::span<wivrn::encoder_settings> encoders)
{
	auto formats = image_formats(encoders[0].bit_depth);

	vk::StructureChain image_info{
	        vk::ImageCreateInfo{
	                .flags = vk::ImageCreateFlagBits::eExtendedUsage | vk::ImageCreateFlagBits::eMutableFormat,
	                .imageType = vk::ImageType::e2D,
	                .format = formats.back(),
	                .extent = {
	                        .width = encoders[0].width,
	                        .height = encoders[0].height,
	                        .depth = 1,
	                },
	                .mipLevels = 1,
	                .arrayLayers = 3, // left, right then alpha
	                .samples = vk::SampleCountFlagBits::e1,
	                .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferSrc,
	        },
	        vk::ImageFormatListCreateInfo{
	                .viewFormatCount = formats.size(),
	                .pViewFormats = formats.data(),
	        },
	};
#if WIVRN_USE_VULKAN_ENCODE
	if (
	        std::get<vk::PhysicalDeviceVideoMaintenance1FeaturesKHR>(vk.feat).videoMaintenance1 and
	        std::ranges::contains(
	                encoders,
	                wivrn::encoder_vulkan,
	                &wivrn::encoder_settings::encoder_name))
	{
		image_info.get().flags |= vk::ImageCreateFlagBits::eVideoProfileIndependentKHR;
		image_info.get().usage |= vk::ImageUsageFlagBits::eVideoEncodeSrcKHR;
	}
#endif

	auto make_image = [&](int i) {
		vk::ImageViewUsageCreateInfo usage{
		        .usage = vk::ImageUsageFlagBits::eStorage,
		};
		image_allocation image{
		        vk.device,
		        image_info.get(),
		        VmaAllocationCreateInfo{.usage = VMA_MEMORY_USAGE_AUTO},
		        std::format("compositor YCbCr image {}", i),
		};
		vk::Image vk_image{image};
		return wivrn::compositor::image{
		        .image{std::move(image)},
		        .view_y{
		                vk.device,
		                {
		                        .pNext = &usage,
		                        .image = vk_image,
		                        .viewType = vk::ImageViewType::e2DArray,
		                        .format = formats[0],
		                        .subresourceRange = {
		                                .aspectMask = vk::ImageAspectFlagBits::ePlane0,
		                                .levelCount = 1,
		                                .layerCount = image_info.get().arrayLayers,
		                        },
		                },
		        },
		        .view_cbcr{
		                vk.device,
		                {
		                        .pNext = &usage,
		                        .image = vk_image,
		                        .viewType = vk::ImageViewType::e2DArray,
		                        .format = formats[1],
		                        .subresourceRange = {
		                                .aspectMask = vk::ImageAspectFlagBits::ePlane1,
		                                .levelCount = 1,
		                                .layerCount = image_info.get().arrayLayers,
		                        },
		                },
		        }};
	};

	return {make_image(0), make_image(1)};
}

vk::raii::Semaphore make_semaphore(wivrn::vk_bundle & vk)
{
	vk::raii::Semaphore res{
	        vk.device,
	        vk::StructureChain{
	                vk::SemaphoreCreateInfo{},
	                vk::SemaphoreTypeCreateInfo{
	                        .semaphoreType = vk::SemaphoreType::eTimeline,
	                },
	        }
	                .get(),
	};
	vk.name(res, "compositor semaphore");
	return res;
}

vk::Extent3D render_extent(const wivrn::from_headset::headset_info_packet & info)
{
	return {
	        .width = info.render_eye_width,
	        .height = info.render_eye_height,
	        .depth = 1,
	};
}

std::vector<wivrn::to_headset::spacewarp_data_shard::overlay_t> extract_spacewarp_overlays(const comp_layer_accum & layer_accum)
{
	using overlay_t = wivrn::to_headset::spacewarp_data_shard::overlay_t;
	std::vector<overlay_t> out;

	// Only extract overlays composited on top of the last opaque projection layer
	int last_opaque_proj = -1;
	for (uint32_t k = 0; k < layer_accum.layer_count; ++k)
	{
		const auto & d = layer_accum.layers[k].data;
		if ((d.type == XRT_LAYER_PROJECTION or d.type == XRT_LAYER_PROJECTION_DEPTH) and
		    (d.flags & XRT_LAYER_COMPOSITION_BLEND_TEXTURE_SOURCE_ALPHA_BIT) == 0)
			last_opaque_proj = static_cast<int>(k);
	}

	auto is_pose_ok = [](const xrt_pose & p) {
		const float q2 = p.orientation.x * p.orientation.x + p.orientation.y * p.orientation.y +
		                 p.orientation.z * p.orientation.z + p.orientation.w * p.orientation.w;
		return std::isfinite(p.position.x) and std::isfinite(p.position.y) and std::isfinite(p.position.z) and
		       std::isfinite(q2) and q2 >= 0.25f and q2 <= 4.0f;
	};

	for (uint32_t k = static_cast<uint32_t>(last_opaque_proj + 1); k < layer_accum.layer_count; ++k)
	{
		if (out.size() >= wivrn::to_headset::spacewarp_data_shard::max_overlays)
			break;
		const auto & d = layer_accum.layers[k].data;
		if (d.type != XRT_LAYER_QUAD and d.type != XRT_LAYER_CYLINDER)
			continue;

		const uint32_t vis = d.type == XRT_LAYER_QUAD ? uint32_t(d.quad.visibility) : uint32_t(d.cylinder.visibility);
		uint8_t flags = 0;
		if (d.flags & XRT_LAYER_COMPOSITION_VIEW_SPACE_BIT)
			flags |= overlay_t::flag_view_space;
		if (vis & XRT_LAYER_EYE_VISIBILITY_LEFT_BIT)
			flags |= overlay_t::flag_eye_left;
		if (vis & XRT_LAYER_EYE_VISIBILITY_RIGHT_BIT)
			flags |= overlay_t::flag_eye_right;
		if ((flags & (overlay_t::flag_eye_left | overlay_t::flag_eye_right)) == 0)
			continue;

		if (d.type == XRT_LAYER_QUAD)
		{
			if (not is_pose_ok(d.quad.pose))
				continue;
			if (not std::isfinite(d.quad.size.x) or not std::isfinite(d.quad.size.y) or
			    d.quad.size.x <= 0.0f or d.quad.size.y <= 0.0f)
				continue;
			out.push_back(overlay_t{
			        .kind = overlay_t::kind_t::quad,
			        .flags = flags,
			        .pose = xrt_cast(d.quad.pose),
			        .params = {d.quad.size.x, d.quad.size.y, 0.0f},
			});
		}
		else
		{
			if (not is_pose_ok(d.cylinder.pose))
				continue;
			if (not std::isfinite(d.cylinder.radius) or d.cylinder.radius <= 0.0f or
			    not std::isfinite(d.cylinder.central_angle) or d.cylinder.central_angle <= 0.0f or
			    d.cylinder.central_angle > 2.0f * 3.14159265f + 1e-3f or
			    not std::isfinite(d.cylinder.aspect_ratio) or d.cylinder.aspect_ratio <= 0.0f)
				continue;
			out.push_back(overlay_t{
			        .kind = overlay_t::kind_t::cylinder,
			        .flags = flags,
			        .pose = xrt_cast(d.cylinder.pose),
			        .params = {d.cylinder.radius, d.cylinder.central_angle, d.cylinder.aspect_ratio},
			});
		}
	}
	return out;
}

} // namespace

namespace wivrn
{

void compositor::timings::add(float us)
{
	int index = this->index;
	this->index = (this->index + 1) % values.size();
	values[index] = us;
}

xrt_result_t compositor::predict_frame(int64_t * out_frame_id,
                                       int64_t * out_wake_time_ns,
                                       int64_t * out_predicted_gpu_time_ns,
                                       int64_t * out_predicted_display_time_ns,
                                       int64_t * out_predicted_display_period_ns)
{
	int64_t frame_id = -1;
	int64_t wake_up_time_ns = 0;
	int64_t present_slop_ns = 0;
	int64_t desired_present_time_ns = 0;
	int64_t predicted_display_time_ns = 0;
	pacer.predict(
	        frame_id,
	        wake_up_time_ns,
	        desired_present_time_ns,
	        present_slop_ns,
	        predicted_display_time_ns);

	frame.waited.id = frame_id;
	frame.waited.desired_present_time_ns = desired_present_time_ns;
	frame.waited.present_slop_ns = present_slop_ns;
	frame.waited.predicted_display_time_ns = predicted_display_time_ns;

	*out_frame_id = frame_id;
	*out_wake_time_ns = wake_up_time_ns;
	*out_predicted_gpu_time_ns = desired_present_time_ns; // Not quite right but close enough.
	*out_predicted_display_time_ns = predicted_display_time_ns;
	*out_predicted_display_period_ns = pacer.get_frame_duration();
	return XRT_SUCCESS;
}

xrt_result_t compositor::mark_frame(int64_t frame_id,
                                    xrt_compositor_frame_point point,
                                    int64_t when_ns)
{
	switch (point)
	{
		case XRT_COMPOSITOR_FRAME_POINT_WOKE:
			trace::instant_feedback("wake_up", when_ns, frame_id);
			return XRT_SUCCESS;
		default:
			assert(false);
	}
	return XRT_ERROR_VULKAN;
}

xrt_result_t compositor::layer_commit(xrt_graphics_sync_handle_t sync_handle)
{
	u_graphics_sync_unref(&sync_handle);

	// Move waited frame to rendering frame, clear waited.
	comp_frame_move_and_clear_locked(&frame.rendering, &frame.waited);

	U_LOG_IFL_D(log_level, "frame %ld commit %d layers", frame.rendering.id, layer_accum.layer_count);

	if (encode_request >= 0 // encoders have not picked up the previous frame
	    or not session.connected() or not session.get_offset())
	{
		comp_frame_clear_locked(&frame.rendering);
		return XRT_SUCCESS;
	}

	int i = acquire_image();
	if (i < 0)
	{
		comp_frame_clear_locked(&frame.rendering);
		return XRT_SUCCESS;
	}

#ifdef XRT_FEATURE_RENDERDOC
	if (auto r = renderdoc())
		r->StartFrameCapture(NULL, NULL);
#endif

	auto & view_info = images[i].view_info;
	images[i].frame_index = frame.rendering.id;
	view_info = {
	        .display_time = session.get_offset().to_headset(frame.rendering.predicted_display_time_ns),
	        .alpha = layer_accum.data.env_blend_mode == XRT_BLEND_MODE_ALPHA_BLEND,
	};

	trace::instant_feedback("begin", frame.rendering.id, os_monotonic_get_ns());

	cmd_pool.reset();
	cmd.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});

	cmd.resetQueryPool(*query_pool, 0, 3);
	cmd.writeTimestamp(vk::PipelineStageFlagBits::eTopOfPipe, *query_pool, 0);

	bool flip_y = false;
	std::array<vk::ImageView, 2> src;
	std::array<xrt_rect, 2> src_rect;
	std::array<xrt_fov, 2> src_fov;
	std::optional<depth_capture::native_depth_input> native_depth;
	bool native_depth_misaligned = false;

	beman::inplace_vector::inplace_vector<vk::ImageMemoryBarrier2, 3> image_barriers;

	// Check if we can pass a layer directly to foveation
	if (layer_accum.layer_count == 1 and
	    (layer_accum.layers[0].data.type == XRT_LAYER_PROJECTION or
	     layer_accum.layers[0].data.type == XRT_LAYER_PROJECTION_DEPTH))
	{
		const auto & layer = layer_accum.layers[0];
		for (int view = 0; view < 2; ++view)
		{
			const auto & data = (layer.data.type == XRT_LAYER_PROJECTION ? layer.data.proj.v : layer.data.depth.v)[view];
			src[view] = get_image_view(
			        &get_layer_image(layer, view, data.sub.image_index),
			        layer.data.flags,
			        data.sub.array_index);
			src_rect[view] = data.sub.rect;
			src_fov[view] = data.fov;
			flip_y = layer.data.flip_y;
			view_info.pose[view] = xrt_cast(data.pose);
			view_info.fov[view] = xrt_cast(data.fov);
		}
		if (layer.data.type == XRT_LAYER_PROJECTION_DEPTH)
		{
			native_depth = extract_native_depth(layer, images[i].frame_index);
		}
	}
	else
	{
		// no fast-path, squash layers
		std::array<xrt_pose, 2> poses;
		const auto extent = images[0].image.info().extent;
		std::tie(poses, src_fov, src_rect) = squasher.do_layers(
		        vk.device,
		        cmd,
		        session.get_hmd(),
		        pacer.get_frame_duration(),
		        frame.rendering,
		        layer_accum,
		        xrt_rect{.extent{.w = int(extent.width), .h = int(extent.height)}});

		src = squasher.get_views();

		for (int view = 0; view < 2; ++view)
		{
			view_info.pose[view] = xrt_cast(poses[view]);
			view_info.fov[view] = xrt_cast(src_fov[view]);
		}

		for (const auto & layer: std::span(layer_accum.layers, layer_accum.layer_count))
		{
			if (layer.data.type == XRT_LAYER_PROJECTION_DEPTH)
			{
				const bool aligned =
				        approx_equal_fov(view_info.fov[0], layer.data.depth.v[0].fov) and
				        approx_equal_fov(view_info.fov[1], layer.data.depth.v[1].fov) and
				        approx_equal_pose(view_info.pose[0], layer.data.depth.v[0].pose) and
				        approx_equal_pose(view_info.pose[1], layer.data.depth.v[1].pose);
				if (aligned)
					native_depth = extract_native_depth(layer, images[i].frame_index);
				else
					native_depth_misaligned = true;
				break;
			}
		}

		image_barriers.push_back(
		        vk::ImageMemoryBarrier2{
		                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
		                .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
		                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
		                .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
		                .oldLayout = vk::ImageLayout::eGeneral,
		                .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
		                .image = squasher.get_image(),
		                .subresourceRange = {
		                        .aspectMask = vk::ImageAspectFlagBits::eColor,
		                        .levelCount = 1,
		                        .layerCount = 2,
		                },
		        });
	}

	image_barriers.push_back(
	        vk::ImageMemoryBarrier2{
	                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
	                .dstAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
	                .oldLayout = vk::ImageLayout::eUndefined,
	                .newLayout = vk::ImageLayout::eGeneral,
	                .image = images[i].image,
	                .subresourceRange = {
	                        .aspectMask = vk::ImageAspectFlagBits::eColor,
	                        .levelCount = 1,
	                        .layerCount = images[i].image.info().arrayLayers,
	                },
	        });

	cmd.pipelineBarrier2({
	        .imageMemoryBarrierCount = uint32_t(image_barriers.size()),
	        .pImageMemoryBarriers = image_barriers.data(),
	});
	image_barriers.clear();

	cmd.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, *query_pool, 1);

	// Stage 4b.1: luma extraction for the optical flow. Must be recorded here, in the same submit
	// as foveation, because on the fast path `src` is the application's swapchain image.
	bool flow_recorded = false;
	{
		static const int flow_mode = [] {
			const char * v = std::getenv("WIVRN_RESIDUAL_FLOW");
			return v ? std::atoi(v) : 0;
		}();
		static const uint32_t flow_scale = [] {
			const char * v = std::getenv("WIVRN_FLOW_SCALE");
			return uint32_t(std::clamp(v ? std::atoi(v) : 1, 1, 8));
		}();
		const bool fast_path = src[0] != squasher.get_views()[0];
		const bool flow_wanted = not flow_failed and
		                         (flow_mode >= 2 or (flow_mode == 1 and session.get_settings()->fps_divider > 1));
		if (flow_wanted)
		{
			const uint32_t w = std::max<int>(src_rect[0].extent.w, 64) / flow_scale;
			const uint32_t h = std::max<int>(src_rect[0].extent.h, 64) / flow_scale;
			if (not flow or flow->luma_width() != w or flow->luma_height() != h)
			{
				flow.reset();
				try
				{
					flow = std::make_unique<residual_flow>(vk, w, h);
					flow->set_result_callback([tx = flow_tx](const residual_flow::result & r) { tx->on_result(r); });
					flow_tx->set_active(true);
				}
				catch (std::exception & e)
				{
					U_LOG_E("residual_flow: initialization failed, disabled: %s", e.what());
					flow_failed = true;
				}
			}
			if (flow)
			{
				if (fast_path != flow_last_fast_path)
					flow->reset();
				flow_last_fast_path = fast_path;
				std::array<flow_pose, 2> flow_poses;
				std::array<flow_fov, 2> flow_fovs;
				for (int e = 0; e < 2; ++e)
				{
					const auto & p = view_info.pose[e];
					flow_poses[e] = {
					        .orientation = {p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w},
					        .position = {p.position.x, p.position.y, p.position.z},
					};
					const auto & f = view_info.fov[e];
					flow_fovs[e] = {.left = f.angleLeft, .right = f.angleRight, .up = f.angleUp, .down = f.angleDown};
				}
				// WayVR panels & co: no residual where they cover the application
				std::vector<flow_overlay> overlays;
				for (const auto & layer: std::span(layer_accum.layers, layer_accum.layer_count))
				{
					const auto & d = layer.data;
					if (d.type != XRT_LAYER_QUAD and d.type != XRT_LAYER_CYLINDER)
						continue;
					const xrt_pose & p = d.type == XRT_LAYER_QUAD ? d.quad.pose : d.cylinder.pose;
					flow_overlay o{
					        .type = d.type == XRT_LAYER_QUAD ? flow_overlay::kind::quad : flow_overlay::kind::cylinder,
					        .view_space = (d.flags & XRT_LAYER_COMPOSITION_VIEW_SPACE_BIT) != 0,
					        .eyes = uint8_t(d.type == XRT_LAYER_QUAD ? d.quad.visibility : d.cylinder.visibility),
					        .pose = {
					                .orientation = {p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w},
					                .position = {p.position.x, p.position.y, p.position.z},
					        },
					};
					if (d.type == XRT_LAYER_QUAD)
					{
						o.width = d.quad.size.x;
						o.height = d.quad.size.y;
					}
					else
					{
						o.radius = d.cylinder.radius;
						o.central_angle = d.cylinder.central_angle;
						o.aspect_ratio = d.cylinder.aspect_ratio;
					}
					overlays.push_back(o);
				}
				flow_recorded = flow->record_luma(cmd, images[i].frame_index, src, src_rect, flip_y, flow_poses, flow_fovs, std::move(overlays));
			}
		}
		else if (flow)
		{
			flow.reset();
			flow_tx->set_active(false);
			flow_tx->reset();
		}
	}

	view_info.foveation = foveation.foveate(
	        vk.device,
	        cmd,
	        images[i].view_y,
	        images[i].view_cbcr,
	        flip_y,
	        src,
	        src_rect,
	        src_fov,
	        view_info.alpha);

	for (auto & encoder: encoders)
	{
		if (encoder->stream_idx == 2 and not view_info.alpha)
			continue;
		else if (encoder->need_transfer or encoder->target_queue == vk.queue.family_index)
		{
			image_barriers.push_back(
			        vk::ImageMemoryBarrier2{
			                .srcStageMask = vk::PipelineStageFlagBits2KHR::eComputeShader,
			                .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
			                .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
			                .dstAccessMask = vk::AccessFlagBits2::eMemoryRead,
			                // For a queue-family ownership transfer in EXCLUSIVE
			                // sharing mode, the release barrier's old/new layout
			                // must match the encoder-side acquire. newLayout is
			                // the encoder's target_layout; per the VkImageMemoryBarrier2
			                // spec the layout transition is executed exactly once
			                // between the queues, so this single QFOT barrier covers
			                // both the queue-family transfer and the layout
			                // transition the encoder needs.
			                .oldLayout = vk::ImageLayout::eGeneral,
			                .newLayout = encoder->target_layout,
			                .srcQueueFamilyIndex = vk.queue.family_index,
			                .dstQueueFamilyIndex = encoder->target_queue,
			                .image = images[i].image,
			                .subresourceRange = {.aspectMask = vk::ImageAspectFlagBits::eColor,
			                                     .baseMipLevel = 0,
			                                     .levelCount = 1,
			                                     .baseArrayLayer = encoder->stream_idx,
			                                     .layerCount = 1},
			        });
		}
	}

	cmd.pipelineBarrier2({
	        .imageMemoryBarrierCount = uint32_t(image_barriers.size()),
	        .pImageMemoryBarriers = image_barriers.data(),
	});
	cmd.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, *query_pool, 2);

	cmd.end();

	const vk::SemaphoreSubmitInfo sem_info{
	        .semaphore = *sem,
	        .value = ++sem_value,
	        .stageMask = vk::PipelineStageFlagBits2::eComputeShader,
	};

	{
		vk::CommandBufferSubmitInfo cmd_info{
		        .commandBuffer = cmd,
		};
		std::unique_lock lock{vk.queue.mutex};
		vk.queue.queue.submit2(vk::SubmitInfo2{
		        .commandBufferInfoCount = 1,
		        .pCommandBufferInfos = &cmd_info,
		        .signalSemaphoreInfoCount = 1,
		        .pSignalSemaphoreInfos = &sem_info,
		});
	}

	pacer.mark_timing_point(COMP_TARGET_TIMING_POINT_SUBMIT_END, frame.rendering.id, os_monotonic_get_ns());
	auto info = pacer.present_to_info(frame.rendering.desired_present_time_ns);

	for (auto & encoder: encoders)
	{
		if (encoder->stream_idx == 2 and not view_info.alpha)
			continue;
		encoder->present_image(
		        images[i].image,
		        sem_info,
		        info.frame_id);
	}

	[[maybe_unused]] auto j = encode_request.exchange(i);
	encode_request.notify_all();
	assert(j == -1);

	// Stage 4b.1: optical flow passes, after the encoders were kicked off
	if (flow_recorded)
		flow->submit(*sem, sem_info.value);

	// Stage 2 / Stage 3 SpaceWarp depth capture runs AFTER color submit & encoder kickoff
	// (0 us added to video encoders). Priority 1 (native OpenXR depth) MUST run BEFORE
	// comp_frame_clear_locked(&frame.rendering) while Monado pins the app depth swapchains.
	// Priority 2 (Stage 3 external depth IPC) is deferred until AFTER waitSemaphores(*sem)
	// completes so the GPU finishes Frame N + DXVK's depth compute shader before SHM read.
	const uint64_t cur_frame_id = images[i].frame_index;
	// Application frame shown by this commit: its projection layer carries the predicted display
	// time the application got from xrWaitFrame
	int64_t app_display_time_ns = 0;
	for (const auto & layer: std::span(layer_accum.layers, layer_accum.layer_count))
		if (layer.data.type == XRT_LAYER_PROJECTION or layer.data.type == XRT_LAYER_PROJECTION_DEPTH)
		{
			app_display_time_ns = layer.data.timestamp;
			break;
		}
	std::shared_ptr<depth_capture> active_depth_cap;
	std::optional<uint64_t> depth_compute_wait;
	vk::Semaphore depth_compute_sem = nullptr;
	bool try_external_depth = false;
	uint64_t prev_compositor_frame_id = 0;
	std::array<std::optional<XrPosef>, 2> sw_hands{};
	std::vector<to_headset::spacewarp_data_shard::overlay_t> sw_overlays;
	{
		std::lock_guard depth_lock(depth_mutex);
		const int64_t now_ns = os_monotonic_get_ns();
		const uint32_t fps_div = session.get_settings()->fps_divider;
		prev_compositor_frame_id = last_compositor_frame_id;

		if (external_depth)
		{
			external_depth->update_server_state(
			        cur_frame_id,
			        now_ns,
			        static_cast<uint8_t>(std::min<uint32_t>(fps_div, 255u)));
		}

		const bool depth_wanted = depth_cap != nullptr and (fps_div > 1 or force_depth_capture);
		if (depth_wanted)
		{
			const int64_t hand_time_ns = app_display_time_ns > 0 ? app_display_time_ns : frame.rendering.predicted_display_time_ns;
			sw_hands = session.get_spacewarp_hand_poses(hand_time_ns);
			sw_overlays = extract_spacewarp_overlays(layer_accum);

			// Priority 1: Native OpenXR XRT_LAYER_PROJECTION_DEPTH
			if (native_depth)
			{
				native_depth->frame_idx = cur_frame_id;
				native_depth->discontinuity = (last_depth_source != depth_source_kind::native_openxr);
				native_depth->hands = sw_hands;
				native_depth->overlays = std::move(sw_overlays);
				depth_compute_wait = depth_cap->submit_native_depth(*native_depth);
				if (depth_compute_wait)
				{
					depth_compute_sem = depth_cap->compute_semaphore();
					active_depth_cap = depth_cap;
				}
				if (last_depth_source != depth_source_kind::native_openxr)
					ext_app_delta.reset();
				last_depth_source = depth_source_kind::native_openxr;
			}
			else if (native_depth_misaligned)
			{
				depth_cap->submit_discontinuity(cur_frame_id, 0);
				ext_app_delta.reset();
				last_depth_source = depth_source_kind::none;
			}
			// Priority 2: Stage 3 external depth IPC sidecar
			else if (external_depth and external_depth->tags_app_frames() and app_display_time_ns > 0)
			{
				// Paired by application frame on ext_depth_thread, without blocking the commit
				{
					std::lock_guard lock(ext_req_mutex);
					ext_requests.push_back({
					        .app_display_time_ns = app_display_time_ns,
					        .frame_id = cur_frame_id,
					        .commit_ns = now_ns,
					        .eye_pose = view_info.pose,
					        .hands = sw_hands,
					        .overlays = std::move(sw_overlays),
					});
				}
				ext_req_cv.notify_one();
			}
			// (acquired after waitSemaphores)
			else if (external_depth)
			{
				try_external_depth = true;
			}
			// Priority 3: Fallback / no depth source available
			else if (last_depth_source != depth_source_kind::none)
			{
				depth_cap->submit_discontinuity(cur_frame_id, 0);
				ext_app_delta.reset();
				last_depth_source = depth_source_kind::none;
			}
		}
		else if (depth_cap and last_depth_source != depth_source_kind::none)
		{
			depth_cap->submit_discontinuity(cur_frame_id, 0);
			ext_app_delta.reset();
			last_depth_source = depth_source_kind::none;
		}
		last_compositor_frame_id = cur_frame_id;
	}

#ifdef XRT_FEATURE_RENDERDOC
	if (auto r = renderdoc())
		r->EndFrameCapture(NULL, NULL);
#endif

	comp_frame_clear_locked(&frame.rendering);

	std::array<vk::Semaphore, 2> wait_sems{*sem, depth_compute_sem};
	std::array<uint64_t, 2> wait_vals{sem_info.value, depth_compute_wait.value_or(0)};
	const uint32_t wait_count = depth_compute_wait.has_value() ? 2u : 1u;

	if (vk.device.waitSemaphores(vk::SemaphoreWaitInfo{
	                                     .semaphoreCount = wait_count,
	                                     .pSemaphores = wait_sems.data(),
	                                     .pValues = wait_vals.data(),
	                             },
	                             U_TIME_1S_IN_NS) == vk::Result::eTimeout)
	{
		U_LOG_IFL_W(log_level, "compositor timeout");
		if (try_external_depth)
		{
			std::lock_guard depth_lock(depth_mutex);
			if (depth_cap and last_depth_source == depth_source_kind::external_ipc)
			{
				ext_app_delta.reset();
				depth_cap->submit_discontinuity(cur_frame_id, spacewarp_flag_external_src);
			}
		}
	}
	else
	{
		auto [res, ts] = query_pool.getResults<uint64_t>(
		        0,
		        3,
		        3 * sizeof(uint64_t),
		        sizeof(uint64_t),
		        vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWait);

		if (res == vk::Result::eSuccess)
		{
			static const auto period = vk.physical_device.getProperties().limits.timestampPeriod;
			squasher_times.add((ts[1] - ts[0]) * period / 1e3);
			foveation_times.add((ts[2] - ts[1]) * period / 1e3);
		}

		// Priority 2: Acquire Stage 3 external depth AFTER GPU work for Frame N completes.
		// Video encoders were already kicked off above, so waiting up to 2.5 ms here adds
		// zero video latency while aligning Frame N depth with Frame N color & pose.
		if (try_external_depth)
		{
			std::lock_guard depth_lock(depth_mutex);
			if (depth_cap and external_depth)
			{
				// WIVRN_EXT_DEPTH_WAIT_US: how long to wait for Frame N depth (diagnostics)
				static const std::chrono::microseconds ext_depth_wait{[] {
					const char * v = std::getenv("WIVRN_EXT_DEPTH_WAIT_US");
					const long us = v ? std::strtol(v, nullptr, 10) : 2500;
					return std::clamp(us, 0L, 20000L);
				}()};
				const auto st = external_depth->wait_and_try_acquire_frame(
				        prev_compositor_frame_id,
				        ext_depth_wait,
				        ext_depth_scratch);
				if (st == external_depth_receiver::acquire_status::ok)
				{
					submit_external_depth_locked(cur_frame_id, view_info.pose, sw_hands, sw_overlays, ext_depth_scratch);
				}
				else if (st == external_depth_receiver::acquire_status::timed_out)
				{
					ext_app_delta.reset();
					depth_cap->submit_discontinuity(cur_frame_id, spacewarp_flag_external_src);
					last_depth_source = depth_source_kind::none;
				}
				else if ((st == external_depth_receiver::acquire_status::stale_or_torn or
				          st == external_depth_receiver::acquire_status::no_new_frame) and
				         last_depth_source == depth_source_kind::external_ipc)
				{
					ext_app_delta.reset();
					depth_cap->submit_discontinuity(cur_frame_id, spacewarp_flag_external_src);
				}
				else if (st == external_depth_receiver::acquire_status::no_producer and
				         last_depth_source != depth_source_kind::none)
				{
					ext_app_delta.reset();
					depth_cap->submit_discontinuity(cur_frame_id, 0);
					last_depth_source = depth_source_kind::none;
				}
			}
		}
	}

	// Now is a good point to garbage collect.
	comp_swapchain_shared_garbage_collect(&cscs);

	return XRT_SUCCESS;
}

xrt_result_t compositor::get_display_refresh_rate(float * hz)
{
	auto settings = session.get_settings();
	// there should not be rounding errors, hz must be one of the available refresh rates
	*hz = frame_rate * settings->fps_divider;
	assert(std::ranges::contains(session.get_info().available_refresh_rates, *hz));
	return XRT_SUCCESS;
}

xrt_result_t compositor::request_display_refresh_rate(float hz)
{
	requested_refresh_rate = hz;
	U_LOG_I("request refresh rate: %fHz", hz);
	if (hz > 0)
	{
		try
		{
			session.send_control(to_headset::refresh_rate_change{.hz = hz});
		}
		catch (std::exception & e)
		{
			U_LOG_W("refresh rate change failed: %s", e.what());
		}
	}
	return XRT_SUCCESS;
}

xrt_result_t compositor::get_view_config(
        xrt_compositor_native * self,
        xrt_view_type view_type,
        xrt_view_config * out_view_config)
{
	const auto & session = reinterpret_cast<compositor *>(self)->session;
	const auto extent = render_extent(session.get_info());
	switch (view_type)
	{
		case XRT_VIEW_TYPE_MONO:
			return XRT_ERROR_UNSUPPORTED_VIEW_TYPE;
		case XRT_VIEW_TYPE_STEREO:
			*out_view_config = {
			        .view_type = XRT_VIEW_TYPE_STEREO,
			        .view_count = 2,
			        .views = {}};
			for (auto & view: std::span(out_view_config->views, out_view_config->view_count))
			{
				view = {
				        .recommended = {
				                .width_pixels = extent.width,
				                .height_pixels = extent.height,
				                .sample_count = 1,
				        },
				        .max = {
				                .width_pixels = extent.width * 2u,
				                .height_pixels = extent.height * 2u,
				                .sample_count = 1,
				        },
				};
			}
			return XRT_SUCCESS;
		case XRT_VIEW_TYPE_QUAD:
		case XRT_VIEW_TYPE_INVALID:
		case XRT_VIEW_TYPE_MAX:
			return XRT_ERROR_UNSUPPORTED_VIEW_TYPE;
	}
	return XRT_ERROR_UNSUPPORTED_VIEW_TYPE;
}

int compositor::acquire_image()
{
	for (auto [i, image]: std::ranges::enumerate_view(images))
	{
		if (not image.busy.exchange(true))
			return i;
	}
	return -1;
}

void compositor::encoder_work(std::stop_token tok)
{
	while (not tok.stop_requested())
	{
		auto req = encode_request.exchange(-1);
		if (req < 0)
		{
			encode_request.wait(req);
			wivrn::trace::cpu_instant(wivrn::trace::cpu_track::compositor, "encoder_work wake", 0, 0);
			continue;
		}

		assert(req < images.size());
		auto & image = images[req];

		wivrn::trace::scope trace_iter(wivrn::trace::cpu_track::compositor, 0, image.frame_index, "encoder_work iter");

		try
		{
			for (auto & encoder: encoders)
			{
				if (encoder->stream_idx < 2 or image.view_info.alpha)
					encoder->encode(session, image.view_info, image.frame_index);
			}
		}
		catch (std::exception & e)
		{
			U_LOG_W("encode error: %s", e.what());
		}
		image.busy = false;
	}
}

void compositor::send_video_stream_description()

{
	to_headset::video_stream_description desc{
	        .width = uint16_t(images[0].image.info().extent.width),
	        .height = uint16_t(images[0].image.info().extent.height),
	        .frame_rate = settings[0].fps,
	};
	get_display_refresh_rate(&desc.refresh_rate);
	static_assert(std::tuple_size_v<decltype(settings)> == std::tuple_size_v<decltype(desc.codec)>);
	std::ranges::transform(settings, desc.codec.begin(), &encoder_settings::codec);
	session.send_control(std::move(desc));
}

compositor::compositor(wivrn_session & session) :
        comp_base{
                .base = {
                        .base = {
                                .info{},
                                .begin_session = method_pointer<&compositor::begin_session>,
                                .end_session = method_pointer<&compositor::end_session>,
                                .predict_frame = method_pointer<&compositor::predict_frame>,
                                .mark_frame = method_pointer<&compositor::mark_frame>,
                                .begin_frame = method_pointer<&compositor::begin_frame>,
                                .discard_frame = method_pointer<&compositor::discard_frame>,
                                .layer_commit = method_pointer<&compositor::layer_commit>,
                                .get_display_refresh_rate = method_pointer<&compositor::get_display_refresh_rate>,
                                .request_display_refresh_rate = method_pointer<&compositor::request_display_refresh_rate>,
                                .destroy = method_pointer<&compositor::destroy>,
                        },
                },
        },
        log_level(debug_get_log_option_log()),
        session(session),
        cmd_pool(vk.device, vk::CommandPoolCreateInfo{
                                    .flags = vk::CommandPoolCreateFlagBits::eTransient,
                                    .queueFamilyIndex = vk.queue.family_index,
                            }),
        query_pool(vk.device, vk::QueryPoolCreateInfo{
                                      .queryType = vk::QueryType::eTimestamp,
                                      .queryCount = 3,
                              }),
        settings(get_encoder_settings(vk, session)),
        images{make_images(vk, cmd_pool, settings)},
        cmd{std::move(vk.device.allocateCommandBuffers({.commandPool = *cmd_pool, .commandBufferCount = 1})[0])},
        sem{make_semaphore(vk)},
        frame_rate(settings[0].fps),
        pacer(U_TIME_1S_IN_NS / frame_rate),
        squasher(vk, render_extent(session.get_info())),
        foveation(vk, images[0].image.info().extent)
{
	comp_base * c_base = this;
	// Ensure we can safely cast pointers
	assert(intptr_t(&base) == intptr_t(this));
	auto res = vk_init_from_given(
	        &c_base->vk,
	        (PFN_vkGetInstanceProcAddr)vk.instance.getProcAddr("vkGetInstanceProcAddr"),
	        *vk.instance,
	        *vk.physical_device,
	        *vk.device,
	        vk.queue.family_index,
	        0,
	        vk.has_device_ext(VK_KHR_EXTERNAL_FENCE_FD_EXTENSION_NAME),
	        vk.has_device_ext(VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME),
	        std::get<vk::PhysicalDeviceVulkan12Features>(vk.feat).timelineSemaphore,
	        true, // in Vulkan 1.2
	        vk.has_instance_ext(VK_EXT_DEBUG_UTILS_EXTENSION_NAME),
	        log_level);
	vk::detail::resultCheck(vk::Result(res), "vk_init_from_given");

	c_base->vk.version = vk_bundle::api_version;
	// vk_init_from_given can't enable calibrated timestamps; do it here.
#ifdef VK_EXT_calibrated_timestamps
	c_base->vk.has_EXT_calibrated_timestamps = vk.has_device_ext(VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
#endif

	// Share monado's vk_bundle so gpu_timestamp_pool reuses its calibration cache.
	wivrn::trace::set_calibration_source(&c_base->vk);

	// vk_init_from_given assumes a graphics queue was provided
	c_base->vk.graphics_queue = nullptr;

	// Monado submits to the main queue from IPC client threads under
	// main_queue->mutex: our own submissions must take the same lock.
	vk::detail::resultCheck(vk::Result(vk_init_mutex(&c_base->vk)), "vk_init_mutex");
	if (c_base->vk.main_queue)
		vk.queue.mutex.share(c_base->vk.main_queue->mutex.mutex);

	{
		comp_vulkan_formats formats{};
		comp_vulkan_formats_check(&c_base->vk, &formats);
		comp_vulkan_formats_copy_to_info(&formats, &base.base.info);
		comp_vulkan_formats_log(log_level, &formats);
	}

	comp_base_init(this);

	// Tie the lifetimes of swapchains to Vulkan.
	xrt_result_t xret = comp_swapchain_shared_init(&cscs, &c_base->vk);
	if (xret != XRT_SUCCESS)
		throw std::runtime_error("comp_swapchain_shared_init failed");

	print_encoders(settings);
	for (auto [i, settings]: std::ranges::enumerate_view(settings))
		encoders[i] = video_encoder::create(vk, settings, i);
	send_video_stream_description();

	u_var_add_root(this, "Compositor", false);
	u_var_add_f32_timing(this, &squasher_times.var, "layers processing");
	u_var_add_f32_timing(this, &foveation_times.var, "foveation");

	flow_tx = std::make_shared<flow_sender>([this](const encoded_flow_frame & f) { this->session.send_spacewarp_flow(f); });

	if (const char * env = std::getenv("WIVRN_FORCE_DEPTH_CAPTURE"); env and std::string_view(env) == "1")
		force_depth_capture = true;

	ext_depth_thread = std::jthread{[this](std::stop_token t) { ext_depth_work(t); }};
	comp_multi_set_frame_predicted_hook(&compositor::on_app_frame_predicted, this);

	if (auto conf = configuration(); conf.external_depth.enabled or force_depth_capture)
	{
		uint16_t max_dim = 384;
		if (const char * env = std::getenv("WIVRN_SPACEWARP_MAX_DEPTH_DIM"); env and *env)
			max_dim = static_cast<uint16_t>(std::clamp(std::atoi(env), 64, int(spacewarp_max_depth_dim)));

		const auto eye_ext = render_extent(session.get_info());
		const uint16_t target_w = static_cast<uint16_t>(std::clamp<uint32_t>(eye_ext.width / 4u, 256u, max_dim) & ~1u);
		const uint16_t target_h = static_cast<uint16_t>(std::clamp<uint32_t>(eye_ext.height / 4u, 256u, max_dim) & ~1u);

		depth_sink_fn default_sink;
		if (const char * env = std::getenv("WIVRN_SPACEWARP_LOG_DEPTH"); env and std::string_view(env) == "1")
		{
			default_sink = [](const encoded_depth_frame & f) {
				U_LOG_D("depth_capture frame=%lu %ux%u comp=%zuB raw=%uB flags=0x%02x",
				        static_cast<unsigned long>(f.frame_idx),
				        f.width,
				        f.height,
				        f.compressed_payload.size(),
				        f.uncompressed_size,
				        f.flags);
			};
		}
		configure_spacewarp_depth(target_w, target_h, std::move(default_sink));
	}

	// Start the thread after everything is initialized
	encoder_thread = std::jthread{[&](std::stop_token t) { encoder_work(t); }};
}

compositor::~compositor()
{
	comp_multi_set_frame_predicted_hook(nullptr, nullptr);
	ext_depth_thread.request_stop();
	ext_req_cv.notify_all();
	{
		std::lock_guard depth_lock(depth_mutex);
		if (external_depth)
			external_depth->cancel_waits();
	}
	if (ext_depth_thread.joinable())
		ext_depth_thread.join();
	u_var_remove_root(this);
	// Joins the flow worker, which sends through the session
	flow.reset();
	{
		std::lock_guard depth_lock(depth_mutex);
		clear_app_frame_target();
		external_depth.reset();
		depth_cap.reset();
	}
	encoder_thread.request_stop();
	encode_request = -2;
	encode_request.notify_all();
	comp_base * c_base = this;
	comp_swapchain_shared_garbage_collect(&cscs);
	comp_swapchain_shared_destroy(&cscs, &c_base->vk);
	comp_base_fini(this);
}

xrt_system_compositor_info compositor::sys_info() const
{
	const auto & info = session.get_info();
	auto [prop, dev_id] = vk.physical_device.getProperties2<vk::PhysicalDeviceProperties2, vk::PhysicalDeviceIDProperties>();
	xrt_system_compositor_info res{
	        .view_type_count = 1,
	        .view_types = {
	                XRT_VIEW_TYPE_STEREO,
	        },
	        .max_layers = squasher.max_layers(prop.properties),
	        .supported_blend_modes = {
	                XRT_BLEND_MODE_OPAQUE,
	                XRT_BLEND_MODE_ALPHA_BLEND,
	        },
	        .supported_blend_mode_count = uint8_t(1 + info.passthrough),
	        .refresh_rate_count = std::min<uint32_t>(info.available_refresh_rates.size(), std::size(res.refresh_rates_hz)),
	        .supports_fov_mutable = true,
	};

	std::ranges::copy(dev_id.deviceUUID, res.compositor_vk_deviceUUID.data);
	std::ranges::copy(dev_id.deviceUUID, res.client_vk_deviceUUID.data);
	std::ranges::copy(std::span(info.available_refresh_rates).subspan(0, res.refresh_rate_count), res.refresh_rates_hz);
	return res;
}

void compositor::set_bitrate(uint32_t bitrate)
{
	for (auto & encoder: encoders)
		encoder->set_bitrate(bitrate);
}

void compositor::set_framerate(float hz)
{
	if (frame_rate.exchange(hz) == hz)
		return;
	U_LOG_IFL_D(log_level, "Framerate change from %.0f to %.0f", frame_rate.load(), hz);
	pacer.set_frame_duration(U_TIME_1S_IN_NS / hz);
	for (auto & encoder: encoders)
		encoder->set_framerate(hz);
}

void compositor::update_foveation(const from_headset::foveation & packet)
{
	foveation.update_foveation(packet);
}

void compositor::update_eye_positions(const from_headset::tracking & tracking)
{
	foveation.update_eye_positions(tracking);
}

void compositor::set_external_gaze(const xrt_quat & gaze)
{
	foveation.set_external_gaze(gaze);
}

void compositor::on_app_frame_predicted(void * self, int64_t frame_id, int64_t predicted_display_time_ns)
{
	auto * c = static_cast<compositor *>(self);
	std::lock_guard lock(c->app_frame_mutex);
	if (c->app_frame_target)
		c->app_frame_target->publish_app_frame(predicted_display_time_ns);
}

void compositor::set_app_frame_target()
{
	std::lock_guard lock(app_frame_mutex);
	app_frame_target = external_depth.get();
}

void compositor::clear_app_frame_target()
{
	std::lock_guard lock(app_frame_mutex);
	app_frame_target = nullptr;
}

void compositor::submit_external_depth_locked(
        uint64_t frame_id,
        const std::array<XrPosef, 2> & eye_pose,
        const std::array<std::optional<XrPosef>, 2> & hands,
        std::span<const to_headset::spacewarp_data_shard::overlay_t> overlays,
        const external_depth_receiver::acquired_frame & frame)
{
	if (frame.discontinuity_only)
	{
		ext_app_delta.reset();
		depth_cap->submit_discontinuity(frame_id, spacewarp_flag_external_src);
		last_depth_source = depth_source_kind::external_ipc;
		return;
	}

	const bool src_discontinuity =
	        (last_depth_source != depth_source_kind::external_ipc) or
	        ((frame.flags & spacewarp_flag_discontinuity) != 0);

	const auto delta = ext_app_delta.update({
	        .frame_id = frame_id,
	        .eye_pose = eye_pose,
	        .has_camera_pose = frame.has_camera_pose,
	        .view_matrix = frame.view_matrix,
	        .pose_flags = frame.pose_flags,
	        .ipd_world = frame.ipd_world,
	        .near_z = frame.near_z,
	        .far_z = frame.far_z,
	        .discontinuity = src_discontinuity,
	});

	uint8_t flags = frame.flags;
	if (src_discontinuity or delta.force_discontinuity)
		flags |= spacewarp_flag_discontinuity;

	depth_cap->submit_cpu_depth(
	        frame_id,
	        frame.width,
	        frame.height,
	        delta.scaled_near_z,
	        delta.scaled_far_z,
	        frame.depth_format,
	        frame.precision_bits,
	        flags,
	        frame.pixels,
	        delta.app_delta,
	        hands,
	        overlays);
	last_depth_source = depth_source_kind::external_ipc;

	using d_st = spacewarp_app_delta_tracker::status;
	switch (delta.st)
	{
		case d_st::ok:
			++ext_delta_diag.ok;
			ext_delta_diag.last_scale = delta.scale;
			break;
		case d_st::first_frame:
			++ext_delta_diag.first;
			ext_delta_diag.last_scale = delta.scale;
			break;
		case d_st::no_pose:
			++ext_delta_diag.no_pose;
			break;
		case d_st::dual_eye_mismatch:
			++ext_delta_diag.mismatch;
			break;
		case d_st::teleport:
			++ext_delta_diag.teleport;
			break;
		case d_st::oblique_proj:
		case d_st::invalid_matrix:
		case d_st::bad_ipd_or_scale:
		case d_st::handedness_flip:
		case d_st::scale_jump:
			++ext_delta_diag.other_rej;
			break;
	}

	const int64_t now_ns = os_monotonic_get_ns();
	if (ext_delta_diag.last_log_ns == 0)
	{
		ext_delta_diag.last_log_ns = now_ns;
	}
	else if (now_ns - ext_delta_diag.last_log_ns >= 5'000'000'000LL)
	{
		U_LOG_I("SpaceWarp app_delta: ok=%u first=%u no_pose=%u mismatch=%u teleport=%u other_rej=%u scale=%.3f",
		        ext_delta_diag.ok,
		        ext_delta_diag.first,
		        ext_delta_diag.no_pose,
		        ext_delta_diag.mismatch,
		        ext_delta_diag.teleport,
		        ext_delta_diag.other_rej,
		        ext_delta_diag.last_scale);
		const float keep_scale = ext_delta_diag.last_scale;
		ext_delta_diag = {};
		ext_delta_diag.last_scale = keep_scale;
		ext_delta_diag.last_log_ns = now_ns;
	}
}

void compositor::ext_depth_work(std::stop_token stop)
{
	pthread_setname_np(pthread_self(), "ext_depth_pair");
	// How long after the commit the depth of a frame may still land (it is then sent late,
	// the headset needs it only when the video frame is displayed)
	static const int64_t late_ns = [] {
		const char * v = std::getenv("WIVRN_EXT_DEPTH_LATE_MS");
		return int64_t(std::clamp(v ? std::atof(v) : 12.0, 0.0, 30.0) * 1e6);
	}();
	using status = external_depth_receiver::acquire_status;
	using outcome = external_depth_receiver::pairing_outcome;

	std::deque<ext_depth_request> pending;
	auto drain_requests = [&](bool block_if_empty) {
		std::unique_lock lock(ext_req_mutex);
		if (block_if_empty and pending.empty())
			ext_req_cv.wait(lock, stop, [&] { return not ext_requests.empty(); });
		while (not ext_requests.empty())
		{
			pending.push_back(std::move(ext_requests.front()));
			ext_requests.pop_front();
		}
	};

	while (not stop.stop_requested())
	{
		drain_requests(true);
		if (pending.empty())
			continue;

		// Cap backlog so a stalled producer never piles up stale requests
		while (pending.size() > 4)
		{
			auto dropped = std::move(pending.front());
			pending.pop_front();
			std::lock_guard depth_lock(depth_mutex);
			if (depth_cap and external_depth)
			{
				external_depth->record_pairing(outcome::late, 0);
				if (last_depth_source == depth_source_kind::external_ipc)
				{
					ext_app_delta.reset();
					depth_cap->submit_discontinuity(dropped.frame_id, spacewarp_flag_external_src);
				}
			}
		}

		std::shared_ptr<external_depth_receiver> wait_ext;
		uint64_t seen_gen = 0;
		int64_t wait_us = 0;

		{
			std::lock_guard depth_lock(depth_mutex);
			if (not depth_cap or not external_depth)
			{
				pending.clear();
				continue;
			}
			wait_ext = external_depth;
			seen_gen = wait_ext->notify_generation();

			while (not pending.empty())
			{
				const auto & req = pending.front();
				const int64_t now_ns = os_monotonic_get_ns();
				bool overwritten = false;
				const status st = external_depth->match_app_frame(req.app_display_time_ns, now_ns, ext_pair_scratch, overwritten);
				const bool expired = now_ns >= req.commit_ns + late_ns or stop.stop_requested();

				if (st == status::ok)
				{
					external_depth->record_pairing(outcome::matched, now_ns - req.commit_ns);
					submit_external_depth_locked(req.frame_id, req.eye_pose, req.hands, req.overlays, ext_pair_scratch);
					pending.pop_front();
					continue;
				}
				if (st == status::timed_out)
				{
					external_depth->record_pairing(outcome::other, 0);
					ext_app_delta.reset();
					depth_cap->submit_discontinuity(req.frame_id, spacewarp_flag_external_src);
					last_depth_source = depth_source_kind::none;
					pending.pop_front();
					continue;
				}
				if (overwritten or expired or (st == status::stale_or_torn) or (st == status::no_producer))
				{
					external_depth->record_pairing(overwritten ? outcome::overwritten : expired ? outcome::late
					                                                                          : outcome::other,
					                               0);
					if (st == status::no_producer and last_depth_source != depth_source_kind::none)
					{
						ext_app_delta.reset();
						depth_cap->submit_discontinuity(req.frame_id, 0);
						last_depth_source = depth_source_kind::none;
					}
					else if (last_depth_source == depth_source_kind::external_ipc)
					{
						ext_app_delta.reset();
						depth_cap->submit_discontinuity(req.frame_id, spacewarp_flag_external_src);
					}
					pending.pop_front();
					continue;
				}

				const int64_t rem_ns = (req.commit_ns + late_ns) - now_ns;
				wait_us = std::clamp<int64_t>((rem_ns + 999) / 1000, 100, 1000);
				break;
			}
		}

		if (not pending.empty() and wait_ext and wait_us > 0 and not stop.stop_requested())
			wait_ext->wait_for_notify(seen_gen, std::chrono::microseconds(wait_us));
	}
}

void compositor::configure_spacewarp_depth(uint16_t width, uint16_t height, depth_sink_fn sink)
{
	uint16_t max_dim = 384;
	if (const char * env = std::getenv("WIVRN_SPACEWARP_MAX_DEPTH_DIM"); env and *env)
		max_dim = static_cast<uint16_t>(std::clamp(std::atoi(env), 64, int(spacewarp_max_depth_dim)));

	const uint16_t clamped_w = static_cast<uint16_t>(std::clamp<uint16_t>(width, 64, max_dim) & ~1u);
	const uint16_t clamped_h = static_cast<uint16_t>(std::clamp<uint16_t>(height, 64, max_dim) & ~1u);

	auto new_depth_cap = std::make_shared<depth_capture>(vk, clamped_w, clamped_h, wrap_depth_sink(std::move(sink)));
	std::shared_ptr<depth_capture> old_depth_cap;
	std::shared_ptr<external_depth_receiver> old_external_depth;

	{
		std::lock_guard depth_lock(depth_mutex);
		clear_app_frame_target();
		if (external_depth)
			external_depth->cancel_waits();
		old_external_depth = std::move(external_depth);
		old_depth_cap = std::exchange(depth_cap, std::move(new_depth_cap));
		ext_app_delta.reset();
		last_depth_source = depth_source_kind::none;

		if (auto conf = configuration(); conf.external_depth.enabled)
		{
			try
			{
				external_depth = std::make_shared<external_depth_receiver>(external_depth_receiver::config{
				        .shm_path = conf.external_depth.shm_path,
				        .udp_port = conf.external_depth.udp_port,
				        .max_frame_age = conf.external_depth.max_frame_age,
				        .timeout = conf.external_depth.timeout,
				        .requested_width = static_cast<uint16_t>(std::min<uint32_t>(clamped_w, ext_depth_ipc::kMaxDim)),
				        .requested_height = static_cast<uint16_t>(std::min<uint32_t>(clamped_h, ext_depth_ipc::kMaxDim)),
				        .requested_format = depth_cap->depth_format(),
				        .requested_precision = depth_cap->precision_bits(),
				});
			}
			catch (const std::exception & e)
			{
				U_LOG_E("External depth receiver disabled: %s", e.what());
			}
		}
		set_app_frame_target();
	}
	// old_depth_cap & old_external_depth drain & join outside depth_mutex
}

void compositor::set_depth_sink(depth_sink_fn sink)
{
	std::lock_guard depth_lock(depth_mutex);
	if (depth_cap)
		depth_cap->set_sink(wrap_depth_sink(std::move(sink)));
}

depth_sink_fn compositor::wrap_depth_sink(depth_sink_fn sink)
{
	// Nothing is sent without a sink, so there is no depth for the residual either
	if (not sink or not flow_tx)
		return sink;
	return [tx = flow_tx, sink = std::move(sink)](const encoded_depth_frame & f) {
		tx->on_depth(f);
		sink(f);
	};
}

void compositor::disable_spacewarp_depth(bool even_if_forced)
{
	std::shared_ptr<depth_capture> old_depth_cap;
	std::shared_ptr<external_depth_receiver> old_external_depth;
	{
		std::lock_guard depth_lock(depth_mutex);
		if (force_depth_capture and not even_if_forced)
		{
			if (depth_cap)
				depth_cap->set_sink({});
			return;
		}
		clear_app_frame_target();
		if (external_depth)
			external_depth->cancel_waits();
		old_external_depth = std::move(external_depth);
		old_depth_cap = std::move(depth_cap);
		ext_app_delta.reset();
		last_depth_source = depth_source_kind::none;
	}
	// old_depth_cap & old_external_depth drain & join outside depth_mutex
}

void compositor::resume()
{
	for (auto & encoder: encoders)
		encoder->reset();
	send_video_stream_description();
}

void compositor::on_feedback(const from_headset::feedback & feedback, const clock_offset & o)
{
	uint8_t stream = feedback.stream_index;
	if (stream >= encoders.size())
		return;
	encoders[stream]->on_feedback(feedback);
	if (not o)
		return;
	pacer.on_feedback(feedback, o);
}

} // namespace wivrn
