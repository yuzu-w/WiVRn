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

#include "stream_spacewarp.h"

#include "application.h"
#include "utils/contains.h"
#include "utils/env.h"
#include "vk/pipeline.h"
#include "vk/shader.h"
#include "xr/instance.h"
#include "xr/session.h"
#include "xr/system.h"

#include <algorithm>
#include <bit>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <spdlog/spdlog.h>
#include <stdexcept>
#include <utility>
#include <vulkan/vulkan_to_string.hpp>

namespace
{
constexpr uint32_t kCylinderSegments = 16;

// Must match std140 eye_params_t / frame_ubo_t in spacewarp.glsl and spacewarp_depth.frag.glsl
struct spacewarp_eye_ubo
{
	glm::mat4 prev_clip_from_cur_view;           // offset   0 (64 B)
	glm::vec4 cur_tan_lr_tb;                     // offset  64 (16 B): (tan(L), tan(R), tan(U), tan(D))
	glm::vec4 depth_params;                      // offset  80 (16 B): const=(zn, zf, const_d, const_ndc_z), real=(out_zn, out_zf, enc_zn, enc_zf)
	glm::vec4 depth_precomp;                     // offset  96 (16 B): (log2(enc_zf/enc_zn)/65535, out_zf/(out_zf-out_zn), (out_zf*out_zn)/(out_zf-out_zn), max(out_zn, min_depth_m))
	glm::vec4 hand_uv_aabb[2];                   // offset 112 (32 B): [u_min, v_min, u_max, v_max]
	glm::mat4 cur_hand_from_cur_view[2];         // offset 144 (128 B)
	glm::mat4 prev_clip_from_cur_view_hand[2];   // offset 272 (128 B)
};
static_assert(sizeof(spacewarp_eye_ubo) == 400);

struct spacewarp_frame_ubo
{
	spacewarp_eye_ubo eyes[2];                   // offset   0 (800 B)
	glm::vec4 mv_scale;                          // offset 800 (16 B): (scale_x, scale_y, scale_z, 0)
	glm::vec4 tex_params;                        // offset 816 (16 B): (depth_w, depth_h, res_uv_scale_x, res_uv_scale_y)
	glm::vec4 residual_and_hand_xy;              // offset 832 (16 B): (res_scale_x, res_scale_y, hand_center_x, hand_center_y)
	glm::vec4 hand_inv_r2_and_cz;                // offset 848 (16 B): (inv_rx2, inv_ry2, inv_rz2, hand_center_z)
	glm::uvec4 control;                          // offset 864 (16 B): (depth_mode, flags, hand_mask, reserved)
};
static_assert(sizeof(spacewarp_frame_ubo) == 880);

// Must match std140 overlay_entry_t / overlay_ubo_t in spacewarp_overlay.glsl
struct spacewarp_overlay_entry_ubo
{
	glm::mat4 cur_clip_from_local[2];            // offset   0 (128 B)
	glm::mat4 prev_clip_from_local[2];           // offset 128 (128 B)
	glm::vec4 geom_params;                       // offset 256 (16 B): quad=(w, h, 0, 0), cyl=(r, angle, half_h, 0)
	glm::uvec4 meta;                             // offset 272 (16 B): (kind, eye_mask, cyl_segments, 0)
};
static_assert(sizeof(spacewarp_overlay_entry_ubo) == 288);

struct spacewarp_overlay_ubo
{
	glm::vec4 mv_scale;                          // offset 0 (16 B)
	spacewarp_overlay_entry_ubo entries[wivrn::to_headset::spacewarp_data_shard::max_overlays];
};
static_assert(sizeof(spacewarp_overlay_ubo) == 16 + 288 * wivrn::to_headset::spacewarp_data_shard::max_overlays);

vk::DeviceSize align_up(vk::DeviceSize value, vk::DeviceSize alignment)
{
	return (value + alignment - 1) & ~(alignment - 1);
}

vk::ImageAspectFlags depth_attachment_aspect(vk::Format format)
{
	switch (format)
	{
		case vk::Format::eD16UnormS8Uint:
		case vk::Format::eD24UnormS8Uint:
		case vk::Format::eD32SfloatS8Uint:
			return vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil;
		default:
			return vk::ImageAspectFlagBits::eDepth;
	}
}

bool is_pose_valid(const XrPosef & pose)
{
	if (not std::isfinite(pose.orientation.x) or
	    not std::isfinite(pose.orientation.y) or
	    not std::isfinite(pose.orientation.z) or
	    not std::isfinite(pose.orientation.w) or
	    not std::isfinite(pose.position.x) or
	    not std::isfinite(pose.position.y) or
	    not std::isfinite(pose.position.z))
		return false;

	const float q_len2 =
	        pose.orientation.x * pose.orientation.x +
	        pose.orientation.y * pose.orientation.y +
	        pose.orientation.z * pose.orientation.z +
	        pose.orientation.w * pose.orientation.w;
	return q_len2 >= 0.25f and q_len2 <= 4.0f;
}

bool is_fov_valid(const XrFovf & fov)
{
	if (not std::isfinite(fov.angleLeft) or
	    not std::isfinite(fov.angleRight) or
	    not std::isfinite(fov.angleUp) or
	    not std::isfinite(fov.angleDown))
		return false;

	constexpr float max_half_angle = 1.56f; // just under pi/2
	if (std::abs(fov.angleLeft) >= max_half_angle or
	    std::abs(fov.angleRight) >= max_half_angle or
	    std::abs(fov.angleUp) >= max_half_angle or
	    std::abs(fov.angleDown) >= max_half_angle)
		return false;

	return fov.angleRight > fov.angleLeft and fov.angleUp > fov.angleDown;
}

glm::dquat to_dquat(const XrQuaternionf & q)
{
	// Construct explicitly (w, x, y, z); do not rely on glm_cast(XrQuaternionf)
	return glm::normalize(glm::dquat(
	        static_cast<double>(q.w),
	        static_cast<double>(q.x),
	        static_cast<double>(q.y),
	        static_cast<double>(q.z)));
}

glm::dvec3 to_dvec3(const XrVector3f & v)
{
	return glm::dvec3(
	        static_cast<double>(v.x),
	        static_cast<double>(v.y),
	        static_cast<double>(v.z));
}

bool pose_jump_exceeded(const XrPosef & prev, const XrPosef & cur, double max_dist = 0.5, double max_angle_deg = 45.0)
{
	const double dist = glm::length(to_dvec3(cur.position) - to_dvec3(prev.position));
	if (dist > max_dist)
		return true;

	const double dot = std::clamp(std::abs(glm::dot(to_dquat(prev.orientation), to_dquat(cur.orientation))), 0.0, 1.0);
	const double angle = 2.0 * std::acos(dot);
	return angle > glm::radians(max_angle_deg);
}

bool app_delta_jump_exceeded(const XrPosef & delta)
{
	const double dist = glm::length(to_dvec3(delta.position));
	if (dist > 2.0)
		return true;

	const double angle = 2.0 * std::acos(std::clamp(std::abs(to_dquat(delta.orientation).w), 0.0, 1.0));
	return angle > glm::radians(45.0);
}

XrPosef invert_pose(const XrPosef & p)
{
	const glm::dquat q_inv = glm::conjugate(to_dquat(p.orientation));
	const glm::dvec3 pos_inv = -(q_inv * to_dvec3(p.position));
	return XrPosef{
	        .orientation = {float(q_inv.x), float(q_inv.y), float(q_inv.z), float(q_inv.w)},
	        .position = {float(pos_inv.x), float(pos_inv.y), float(pos_inv.z)},
	};
}

XrPosef midpoint_pose(const XrPosef & left, const XrPosef & right)
{
	glm::dquat q0 = to_dquat(left.orientation);
	glm::dquat q1 = to_dquat(right.orientation);
	if (glm::dot(q0, q1) < 0.0)
		q1 = -q1;
	const glm::dquat q = glm::normalize(q0 + q1);
	const glm::dvec3 p = 0.5 * (to_dvec3(left.position) + to_dvec3(right.position));
	return XrPosef{
	        .orientation = {float(q.x), float(q.y), float(q.z), float(q.w)},
	        .position = {float(p.x), float(p.y), float(p.z)},
	};
}

bool is_identity_pose(const XrPosef & p)
{
	constexpr float eps = 1e-7f;
	return std::abs(p.position.x) <= eps and
	       std::abs(p.position.y) <= eps and
	       std::abs(p.position.z) <= eps and
	       std::abs(p.orientation.x) <= eps and
	       std::abs(p.orientation.y) <= eps and
	       std::abs(p.orientation.z) <= eps and
	       std::abs(std::abs(p.orientation.w) - 1.0f) <= eps;
}

glm::dmat4 pose_to_dmat4(const XrPosef & pose)
{
	glm::dmat4 m = glm::mat4_cast(to_dquat(pose.orientation));
	m[3] = glm::dvec4(to_dvec3(pose.position), 1.0);
	return m;
}

glm::dmat4 pose_to_view_dmat4(const XrPosef & pose)
{
	const glm::dquat q_inv = glm::conjugate(to_dquat(pose.orientation));
	const glm::dvec3 p = to_dvec3(pose.position);
	glm::dmat4 m = glm::mat4_cast(q_inv);
	m[3] = glm::dvec4(-(q_inv * p), 1.0);
	return m;
}

glm::dmat4 spacewarp_projection_matrix(const XrFovf & fov, double zn, double zf)
{
	const double l = std::tan(static_cast<double>(fov.angleLeft));
	const double r = std::tan(static_cast<double>(fov.angleRight));
	const double t = std::tan(static_cast<double>(fov.angleUp));
	const double b = std::tan(static_cast<double>(fov.angleDown));

	// Vulkan clip-space Standard-Z [0, 1], Y-down (-1 = angleUp, +1 = angleDown).
	// GLM mat4 constructor takes columns!
	// clang-format off
	return glm::dmat4{
	        { 2.0 / (r - l),     0.0,               0.0,                     0.0  },
	        { 0.0,               2.0 / (b - t),     0.0,                     0.0  },
	        { (r + l) / (r - l), (t + b) / (b - t), -zf / (zf - zn),        -1.0  },
	        { 0.0,               0.0,               -(zf * zn) / (zf - zn),  0.0  },
	};
	// clang-format on
}

glm::vec3 compute_mv_scale(uint32_t mv_flip)
{
	if (mv_flip & 0x20u)
		return glm::vec3(0.0f);

	glm::vec3 s{1.0f, 1.0f, 1.0f};
	if (mv_flip & 0x01u)
		s.x = -s.x;
	if (mv_flip & 0x02u)
		s.y = -s.y;
	if (mv_flip & 0x04u)
		s.z = -s.z;
	if (mv_flip & 0x08u)
	{
		s.x *= 0.5f;
		s.y *= 0.5f;
	}
	if (mv_flip & 0x10u)
		s.z *= 2.0f;
	return s;
}

// Projects a local bounding box (center +/- radii) from hand space into eye UV space [u_min, v_min, u_max, v_max].
// Returns (2, 2, -1, -1) if completely off-screen/behind the eye.
glm::vec4 project_hand_uv_aabb(
        const glm::dmat4 & cur_view_from_hand,
        const glm::dmat4 & cur_proj,
        const glm::dvec3 & center,
        const glm::dvec3 & radii)
{
	const glm::vec4 disabled(2.0f, 2.0f, -1.0f, -1.0f);
	bool any_in_front = false;
	bool any_near_or_behind = false;
	double u_min = 1e9, v_min = 1e9, u_max = -1e9, v_max = -1e9;

	for (int sx: {-1, 1})
	{
		for (int sy: {-1, 1})
		{
			for (int sz: {-1, 1})
			{
				const glm::dvec4 corner(
				        center.x + sx * radii.x,
				        center.y + sy * radii.y,
				        center.z + sz * radii.z,
				        1.0);
				const glm::dvec4 view_p = cur_view_from_hand * corner;
				if (view_p.z >= -0.02)
				{
					any_near_or_behind = true;
					continue;
				}
				any_in_front = true;
				const glm::dvec4 clip = cur_proj * view_p;
				if (clip.w <= 1e-4)
				{
					any_near_or_behind = true;
					continue;
				}
				const double u = (clip.x / clip.w) * 0.5 + 0.5;
				const double v = (clip.y / clip.w) * 0.5 + 0.5;
				u_min = std::min(u_min, u);
				u_max = std::max(u_max, u);
				v_min = std::min(v_min, v);
				v_max = std::max(v_max, v);
			}
		}
	}

	if (not any_in_front)
		return disabled;
	if (any_near_or_behind)
		return glm::vec4(0.0f, 0.0f, 1.0f, 1.0f);

	constexpr double pad = 0.01;
	u_min -= pad;
	v_min -= pad;
	u_max += pad;
	v_max += pad;
	if (u_max < 0.0 or u_min > 1.0 or v_max < 0.0 or v_min > 1.0)
		return disabled;

	return glm::vec4(
	        float(std::clamp(u_min, 0.0, 1.0)),
	        float(std::clamp(v_min, 0.0, 1.0)),
	        float(std::clamp(u_max, 0.0, 1.0)),
	        float(std::clamp(v_max, 0.0, 1.0)));
}
} // namespace

stream_spacewarp::acquired_frame::acquired_frame(acquired_frame && other) noexcept :
        owner(std::exchange(other.owner, nullptr)),
        mv_index_(std::exchange(other.mv_index_, -1)),
        depth_index_(std::exchange(other.depth_index_, -1)),
        mv_acquired_(std::exchange(other.mv_acquired_, false)),
        depth_acquired_(std::exchange(other.depth_acquired_, false))
{}

stream_spacewarp::acquired_frame & stream_spacewarp::acquired_frame::operator=(acquired_frame && other) noexcept
{
	if (this != &other)
	{
		release();
		owner = std::exchange(other.owner, nullptr);
		mv_index_ = std::exchange(other.mv_index_, -1);
		depth_index_ = std::exchange(other.depth_index_, -1);
		mv_acquired_ = std::exchange(other.mv_acquired_, false);
		depth_acquired_ = std::exchange(other.depth_acquired_, false);
	}
	return *this;
}

stream_spacewarp::acquired_frame::~acquired_frame()
{
	try
	{
		release();
	}
	catch (std::exception & e)
	{
		spdlog::warn("stream_spacewarp: exception releasing swapchain in destructor: {}", e.what());
	}
	catch (...)
	{
		spdlog::warn("stream_spacewarp: unknown exception releasing swapchain in destructor");
	}
}

void stream_spacewarp::acquired_frame::release()
{
	if (not owner)
		return;

	// Release in reverse acquisition order; always attempt both even if one throws.
	std::exception_ptr first_error;
	if (depth_acquired_)
	{
		depth_acquired_ = false;
		try
		{
			owner->depth_swapchain.release();
		}
		catch (...)
		{
			first_error = std::current_exception();
		}
	}
	if (mv_acquired_)
	{
		mv_acquired_ = false;
		try
		{
			owner->mv_swapchain.release();
		}
		catch (...)
		{
			if (not first_error)
				first_error = std::current_exception();
		}
	}
	owner = nullptr;
	mv_index_ = -1;
	depth_index_ = -1;
	if (first_error)
		std::rethrow_exception(first_error);
}

stream_spacewarp::stream_spacewarp(
        xr::instance & instance,
        xr::system & system,
        xr::session & session,
        vk::raii::Device & device,
        vk::raii::PhysicalDevice & physical_device) :
        device(device),
        mv_extent(system.space_warp_recommended_extent())
{
	if (not system.space_warp_supported() or mv_extent.width <= 0 or mv_extent.height <= 0)
		throw std::runtime_error("XR_FB_space_warp is not supported or reported zero recommended extent");

	const auto & traits = application::get_hmd_traits();
	live_enabled_ = traits.spacewarp_enabled;
	live_mv_flip_ = traits.spacewarp_mv_flip;
	live_const_depth_m_ = traits.spacewarp_const_depth_m;
	live_near_z_ = traits.spacewarp_near_z;
	live_far_z_ = traits.spacewarp_far_z;
	live_force_skip_ = traits.spacewarp_debug_force_skip;
	live_force_const_depth_ = env<bool>("spacewarp_force_const_depth").value_or(false);
	live_min_depth_m_ = std::max(env<float>("spacewarp_min_depth_m").value_or(default_min_depth_m), 0.0f);
	live_depth_scale_ = std::clamp(env<float>("spacewarp_depth_scale").value_or(1.0f), 0.01f, 100.0f);
	live_residual_ = env<bool>("spacewarp_residual").value_or(true);
	live_residual_scale_ = std::clamp(env<float>("spacewarp_residual_scale").value_or(1.0f), -4.0f, 4.0f);
	live_app_delta_mode_ = std::min(env<uint32_t>("spacewarp_app_delta_mode").value_or(1u), 3u);
	live_gpu_boost_ = env<bool>("spacewarp_gpu_boost").value_or(true);
	live_overlay_mask_ = env<bool>("spacewarp_overlay_mask").value_or(true);
	live_hands_ = env<bool>("spacewarp_hands").value_or(true);
	live_hand_radius_ = std::clamp(env<float>("spacewarp_hand_radius").value_or(1.0f), 0.25f, 3.0f);

	// Negotiate MV & Depth formats against both xrEnumerateSwapchainFormats and Vulkan attachment features
	const auto xr_formats = session.get_swapchain_formats();

	constexpr std::array mv_candidates{
	        vk::Format::eR16G16B16A16Sfloat,
	};
	for (vk::Format fmt: mv_candidates)
	{
		if (utils::contains(xr_formats, fmt) and
		    (physical_device.getFormatProperties(fmt).optimalTilingFeatures & vk::FormatFeatureFlagBits::eColorAttachment))
		{
			mv_format_ = fmt;
			break;
		}
	}
	if (mv_format_ == vk::Format::eUndefined)
		throw std::runtime_error("XR_FB_space_warp requires VK_FORMAT_R16G16B16A16_SFLOAT swapchain format");

	const bool prefer_d16 = env<bool>("spacewarp_depth_d16").value_or(false);
	const std::array depth_candidates_d32{
	        vk::Format::eD32Sfloat,
	        vk::Format::eD24UnormS8Uint,
	        vk::Format::eX8D24UnormPack32,
	        vk::Format::eD32SfloatS8Uint,
	        vk::Format::eD16Unorm,
	};
	const std::array depth_candidates_d16{
	        vk::Format::eD16Unorm,
	        vk::Format::eD32Sfloat,
	        vk::Format::eD24UnormS8Uint,
	        vk::Format::eX8D24UnormPack32,
	        vk::Format::eD32SfloatS8Uint,
	};
	for (vk::Format fmt: prefer_d16 ? depth_candidates_d16 : depth_candidates_d32)
	{
		if (utils::contains(xr_formats, fmt) and
		    (physical_device.getFormatProperties(fmt).optimalTilingFeatures & vk::FormatFeatureFlagBits::eDepthStencilAttachment))
		{
			depth_format_ = fmt;
			break;
		}
	}
	if (depth_format_ == vk::Format::eUndefined)
		throw std::runtime_error("No supported depth swapchain format available for XR_FB_space_warp");

	if (depth_format_ == vk::Format::eD16Unorm)
		spdlog::warn("XR_FB_space_warp using D16_UNORM depth swapchain; clamping farZ <= 100m for precision");

	// Create MV & Depth OpenXR swapchains (no foveation FDM, no TRANSFER_DST/STORAGE)
	mv_swapchain = xr::swapchain(
	        instance,
	        session,
	        device,
	        mv_format_,
	        mv_extent.width,
	        mv_extent.height,
	        1,
	        view_count,
	        false,
	        false);

	depth_swapchain = xr::swapchain(
	        instance,
	        session,
	        device,
	        depth_format_,
	        mv_extent.width,
	        mv_extent.height,
	        1,
	        view_count,
	        false,
	        false);

	spdlog::info("Initialized XR_FB_space_warp (multiview): {}x{}, MV={} ({} images), Depth={} ({} images)",
	             mv_extent.width,
	             mv_extent.height,
	             vk::to_string(mv_format_),
	             mv_swapchain.images().size(),
	             vk::to_string(depth_format_),
	             depth_swapchain.images().size());

	// Single multiview RenderPass covering both eyes (Color = MV, Depth = Depth)
	std::array attachments{
	        vk::AttachmentDescription{
	                .format = mv_format_,
	                .samples = vk::SampleCountFlagBits::e1,
	                .loadOp = vk::AttachmentLoadOp::eDontCare,
	                .storeOp = vk::AttachmentStoreOp::eStore,
	                .stencilLoadOp = vk::AttachmentLoadOp::eDontCare,
	                .stencilStoreOp = vk::AttachmentStoreOp::eDontCare,
	                .initialLayout = vk::ImageLayout::eUndefined,
	                .finalLayout = vk::ImageLayout::eColorAttachmentOptimal,
	        },
	        vk::AttachmentDescription{
	                .format = depth_format_,
	                .samples = vk::SampleCountFlagBits::e1,
	                .loadOp = vk::AttachmentLoadOp::eDontCare,
	                .storeOp = vk::AttachmentStoreOp::eStore,
	                .stencilLoadOp = vk::AttachmentLoadOp::eDontCare,
	                .stencilStoreOp = vk::AttachmentStoreOp::eDontCare,
	                .initialLayout = vk::ImageLayout::eUndefined,
	                .finalLayout = vk::ImageLayout::eDepthStencilAttachmentOptimal,
	        },
	};

	vk::AttachmentReference color_ref{
	        .attachment = 0,
	        .layout = vk::ImageLayout::eColorAttachmentOptimal,
	};
	vk::AttachmentReference depth_ref{
	        .attachment = 1,
	        .layout = vk::ImageLayout::eDepthStencilAttachmentOptimal,
	};

	vk::SubpassDescription subpass{
	        .pipelineBindPoint = vk::PipelineBindPoint::eGraphics,
	        .colorAttachmentCount = 1,
	        .pColorAttachments = &color_ref,
	        .pDepthStencilAttachment = &depth_ref,
	};

	std::array dependencies{
	        vk::SubpassDependency{
	                .srcSubpass = vk::SubpassExternal,
	                .dstSubpass = 0,
	                .srcStageMask = vk::PipelineStageFlagBits::eColorAttachmentOutput |
	                                vk::PipelineStageFlagBits::eEarlyFragmentTests |
	                                vk::PipelineStageFlagBits::eLateFragmentTests,
	                .dstStageMask = vk::PipelineStageFlagBits::eColorAttachmentOutput |
	                                vk::PipelineStageFlagBits::eEarlyFragmentTests |
	                                vk::PipelineStageFlagBits::eLateFragmentTests,
	                .srcAccessMask = {},
	                .dstAccessMask = vk::AccessFlagBits::eColorAttachmentWrite |
	                                 vk::AccessFlagBits::eDepthStencilAttachmentWrite,
	        },
	        vk::SubpassDependency{
	                .srcSubpass = 0,
	                .dstSubpass = vk::SubpassExternal,
	                .srcStageMask = vk::PipelineStageFlagBits::eColorAttachmentOutput |
	                                vk::PipelineStageFlagBits::eEarlyFragmentTests |
	                                vk::PipelineStageFlagBits::eLateFragmentTests,
	                .dstStageMask = vk::PipelineStageFlagBits::eBottomOfPipe,
	                .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite |
	                                 vk::AccessFlagBits::eDepthStencilAttachmentWrite,
	                .dstAccessMask = {},
	        },
	};

	const uint32_t view_mask = (1u << view_count) - 1u;
	const uint32_t correlation_mask = view_mask;
	vk::StructureChain rp_chain{
	        vk::RenderPassCreateInfo{
	                .attachmentCount = static_cast<uint32_t>(attachments.size()),
	                .pAttachments = attachments.data(),
	                .subpassCount = 1,
	                .pSubpasses = &subpass,
	                .dependencyCount = static_cast<uint32_t>(dependencies.size()),
	                .pDependencies = dependencies.data(),
	        },
	        vk::RenderPassMultiviewCreateInfo{
	                .subpassCount = 1,
	                .pViewMasks = &view_mask,
	                .correlationMaskCount = 1,
	                .pCorrelationMasks = &correlation_mask,
	        },
	};
	renderpass = vk::raii::RenderPass(device, rp_chain.get<vk::RenderPassCreateInfo>());

	// Allocate double-buffered host-visible UBO (frame_ubo at 0, overlay_ubo at overlay_ubo_offset_)
	const vk::DeviceSize ubo_align = std::max<vk::DeviceSize>(
	        256,
	        physical_device.getProperties().limits.minUniformBufferOffsetAlignment);
	overlay_ubo_offset_ = align_up(sizeof(spacewarp_frame_ubo), ubo_align);
	const vk::DeviceSize ubo_total_bytes = overlay_ubo_offset_ + sizeof(spacewarp_overlay_ubo);
	for (auto & ubo: ubo_slots)
	{
		ubo = buffer_allocation(
		        device,
		        vk::BufferCreateInfo{
		                .size = ubo_total_bytes,
		                .usage = vk::BufferUsageFlagBits::eUniformBuffer,
		        },
		        VmaAllocationCreateInfo{
		                .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT,
		                .usage = VMA_MEMORY_USAGE_AUTO,
		        },
		        "spacewarp multiview ubo");
	}

	// Stage 1 / frame_skip pipeline layout (binding 0 = frame UBO, push descriptors)
	const vk::DescriptorSetLayoutBinding ubo_binding{
	        .binding = 0,
	        .descriptorType = vk::DescriptorType::eUniformBuffer,
	        .descriptorCount = 1,
	        .stageFlags = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
	};
	const_ds_layout = vk::raii::DescriptorSetLayout(
	        device,
	        vk::DescriptorSetLayoutCreateInfo{
	                .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
	                .bindingCount = 1,
	                .pBindings = &ubo_binding,
	        });
	{
		vk::DescriptorSetLayout set_layout = *const_ds_layout;
		pipeline_layout = vk::raii::PipelineLayout(
		        device,
		        vk::PipelineLayoutCreateInfo{
		                .setLayoutCount = 1,
		                .pSetLayouts = &set_layout,
		                .pushConstantRangeCount = 0,
		                .pPushConstantRanges = nullptr,
		        });
	}

	auto vertex_shader = load_shader(device, "spacewarp.vert");
	auto fragment_shader = load_shader(device, "spacewarp.frag");

	auto make_pipeline = [&](vk::ShaderModule vert,
	                         vk::ShaderModule frag,
	                         vk::PipelineLayout layout,
	                         vk::CullModeFlags cull_mode) {
		vk::pipeline_builder pipeline_info{
		        .flags = {},
		        .Stages = {
		                {
		                        .stage = vk::ShaderStageFlagBits::eVertex,
		                        .module = vert,
		                        .pName = "main",
		                },
		                {
		                        .stage = vk::ShaderStageFlagBits::eFragment,
		                        .module = frag,
		                        .pName = "main",
		                },
		        },
		        .InputAssemblyState = {{
		                .topology = vk::PrimitiveTopology::eTriangleList,
		        }},
		        .Viewports = {{
		                .x = 0.0f,
		                .y = 0.0f,
		                .width = static_cast<float>(mv_extent.width),
		                .height = static_cast<float>(mv_extent.height),
		                .minDepth = 0.0f,
		                .maxDepth = 1.0f,
		        }},
		        .Scissors = {{
		                .offset = {0, 0},
		                .extent = {
		                        .width = static_cast<uint32_t>(mv_extent.width),
		                        .height = static_cast<uint32_t>(mv_extent.height),
		                },
		        }},
		        .RasterizationState = {{
		                .polygonMode = vk::PolygonMode::eFill,
		                .cullMode = cull_mode,
		                .frontFace = vk::FrontFace::eCounterClockwise,
		                .lineWidth = 1.0f,
		        }},
		        .MultisampleState = {{
		                .rasterizationSamples = vk::SampleCountFlagBits::e1,
		        }},
		        .DepthStencilState = {{
		                .depthTestEnable = VK_TRUE,
		                .depthWriteEnable = VK_TRUE,
		                .depthCompareOp = vk::CompareOp::eAlways,
		                .depthBoundsTestEnable = VK_FALSE,
		                .stencilTestEnable = VK_FALSE,
		        }},
		        .ColorBlendState = {.flags = {}},
		        .ColorBlendAttachments = {{
		                .blendEnable = VK_FALSE,
		                .colorWriteMask = vk::ColorComponentFlagBits::eR |
		                                  vk::ColorComponentFlagBits::eG |
		                                  vk::ColorComponentFlagBits::eB |
		                                  vk::ColorComponentFlagBits::eA,
		        }},
		        .layout = layout,
		        .renderPass = *renderpass,
		        .subpass = 0,
		};
		return device.createGraphicsPipeline(application::get_pipeline_cache(), pipeline_info);
	};

	pipeline_const = make_pipeline(*vertex_shader, *fragment_shader, *pipeline_layout, vk::CullModeFlagBits::eNone);

	// 3D overlay pipeline (quad / cylinder layers drawn in OpenXR painter's order in the same RenderPass)
	overlay_ds_layout = vk::raii::DescriptorSetLayout(
	        device,
	        vk::DescriptorSetLayoutCreateInfo{
	                .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
	                .bindingCount = 1,
	                .pBindings = &ubo_binding,
	        });
	{
		vk::DescriptorSetLayout set_layout = *overlay_ds_layout;
		vk::PushConstantRange ov_pc{
		        .stageFlags = vk::ShaderStageFlagBits::eVertex,
		        .offset = 0,
		        .size = sizeof(uint32_t),
		};
		pipeline_layout_overlay = vk::raii::PipelineLayout(
		        device,
		        vk::PipelineLayoutCreateInfo{
		                .setLayoutCount = 1,
		                .pSetLayouts = &set_layout,
		                .pushConstantRangeCount = 1,
		                .pPushConstantRanges = &ov_pc,
		        });
		auto ov_vert = load_shader(device, "spacewarp_overlay.vert");
		auto ov_frag = load_shader(device, "spacewarp_overlay.frag");
		pipeline_overlay = make_pipeline(*ov_vert, *ov_frag, *pipeline_layout_overlay, vk::CullModeFlagBits::eBack);
	}

	// Stage 2 real-depth pipeline: optional, Stage 1 constant depth keeps working without it
	try
	{
		const auto features = physical_device.getFormatProperties(vk::Format::eR16Uint).optimalTilingFeatures;
		if (not(features & vk::FormatFeatureFlagBits::eSampledImage))
			throw std::runtime_error("VK_FORMAT_R16_UINT is not sampleable");

		depth_rx_sampler = vk::raii::Sampler(
		        device,
		        vk::SamplerCreateInfo{
		                .magFilter = vk::Filter::eNearest,
		                .minFilter = vk::Filter::eNearest,
		                .mipmapMode = vk::SamplerMipmapMode::eNearest,
		                .addressModeU = vk::SamplerAddressMode::eClampToEdge,
		                .addressModeV = vk::SamplerAddressMode::eClampToEdge,
		                .addressModeW = vk::SamplerAddressMode::eClampToEdge,
		                .maxLod = 0.0f,
		                .unnormalizedCoordinates = VK_FALSE,
		        });

		// Stage 4b.2 residual motion: bilinear R8G8_SNORM (mandatory linear filtering format)
		flow_sampler = vk::raii::Sampler(
		        device,
		        vk::SamplerCreateInfo{
		                .magFilter = vk::Filter::eLinear,
		                .minFilter = vk::Filter::eLinear,
		                .mipmapMode = vk::SamplerMipmapMode::eNearest,
		                .addressModeU = vk::SamplerAddressMode::eClampToEdge,
		                .addressModeV = vk::SamplerAddressMode::eClampToEdge,
		                .addressModeW = vk::SamplerAddressMode::eClampToEdge,
		                .maxLod = 0.0f,
		                .unnormalizedCoordinates = VK_FALSE,
		        });
		allocate_flow_slot(flow_dummy, 1, 1);

		std::array bindings{
		        ubo_binding,
		        vk::DescriptorSetLayoutBinding{
		                .binding = 1,
		                .descriptorType = vk::DescriptorType::eCombinedImageSampler,
		                .descriptorCount = 1,
		                .stageFlags = vk::ShaderStageFlagBits::eFragment,
		        },
		        vk::DescriptorSetLayoutBinding{
		                .binding = 2,
		                .descriptorType = vk::DescriptorType::eCombinedImageSampler,
		                .descriptorCount = 1,
		                .stageFlags = vk::ShaderStageFlagBits::eFragment,
		        },
		};
		depth_ds_layout = vk::raii::DescriptorSetLayout(
		        device,
		        vk::DescriptorSetLayoutCreateInfo{
		                .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
		                .bindingCount = uint32_t(bindings.size()),
		                .pBindings = bindings.data(),
		        });

		vk::DescriptorSetLayout set_layout = *depth_ds_layout;
		pipeline_layout_depth = vk::raii::PipelineLayout(
		        device,
		        vk::PipelineLayoutCreateInfo{
		                .setLayoutCount = 1,
		                .pSetLayouts = &set_layout,
		                .pushConstantRangeCount = 0,
		                .pPushConstantRanges = nullptr,
		        });

		auto depth_fragment_shader = load_shader(device, "spacewarp_depth.frag");
		pipeline_depth = make_pipeline(*vertex_shader, *depth_fragment_shader, *pipeline_layout_depth, vk::CullModeFlagBits::eNone);
		depth_path_available_ = true;
		spdlog::info("XR_FB_space_warp real-depth pipeline ready (multiview R16_UINT 2-layer, force_const_depth={}, overlays={}, hands={})",
		             live_force_const_depth_,
		             live_overlay_mask_,
		             live_hands_);
	}
	catch (std::exception & e)
	{
		spdlog::warn("XR_FB_space_warp real-depth pipeline unavailable, constant depth only: {}", e.what());
		pipeline_depth = nullptr;
		pipeline_layout_depth = nullptr;
		depth_ds_layout = nullptr;
		depth_rx_sampler = nullptr;
		flow_sampler = nullptr;
		flow_dummy = {};
		depth_path_available_ = false;
	}

	// Pre-create 2-layer e2DArray ImageViews for both swapchains (multiview)
	const auto & mv_images = mv_swapchain.images();
	mv_image_views.reserve(mv_images.size());
	for (vk::Image img: mv_images)
	{
		mv_image_views.emplace_back(
		        device,
		        vk::ImageViewCreateInfo{
		                .image = img,
		                .viewType = vk::ImageViewType::e2DArray,
		                .format = mv_format_,
		                .subresourceRange = {
		                        .aspectMask = vk::ImageAspectFlagBits::eColor,
		                        .baseMipLevel = 0,
		                        .levelCount = 1,
		                        .baseArrayLayer = 0,
		                        .layerCount = view_count,
		                },
		        });
	}

	const vk::ImageAspectFlags depth_aspect = depth_attachment_aspect(depth_format_);
	const auto & depth_images = depth_swapchain.images();
	depth_image_views.reserve(depth_images.size());
	for (vk::Image img: depth_images)
	{
		depth_image_views.emplace_back(
		        device,
		        vk::ImageViewCreateInfo{
		                .image = img,
		                .viewType = vk::ImageViewType::e2DArray,
		                .format = depth_format_,
		                .subresourceRange = {
		                        .aspectMask = depth_aspect,
		                        .baseMipLevel = 0,
		                        .levelCount = 1,
		                        .baseArrayLayer = 0,
		                        .layerCount = view_count,
		                },
		        });
	}

	// Lazily populated (mv_idx, depth_idx) multiview framebuffer cache
	framebuffers.reserve(mv_images.size() * depth_images.size());
	for (size_t i = 0; i < mv_images.size() * depth_images.size(); ++i)
		framebuffers.emplace_back(nullptr);
}

stream_spacewarp::~stream_spacewarp()
{
	try
	{
		device.waitIdle();
	}
	catch (...)
	{
	}
}

void stream_spacewarp::poll_live_properties()
{
	if ((prop_poll_counter_++ % 45u) != 0u)
		return;

#ifdef __ANDROID__
	const auto & traits = application::get_hmd_traits();
	const bool new_enabled = env<bool>("spacewarp_enabled").value_or(traits.spacewarp_enabled);
	const uint32_t new_mv_flip = env<uint32_t>("spacewarp_mv_flip").value_or(traits.spacewarp_mv_flip);
	const float new_const_depth = env<float>("spacewarp_const_depth_m").value_or(traits.spacewarp_const_depth_m);
	const float new_near_z = env<float>("spacewarp_near_z").value_or(traits.spacewarp_near_z);
	const float new_far_z = env<float>("spacewarp_far_z").value_or(traits.spacewarp_far_z);
	const bool new_force_skip = env<bool>("spacewarp_debug_force_skip").value_or(traits.spacewarp_debug_force_skip);
	const bool new_force_const_depth = env<bool>("spacewarp_force_const_depth").value_or(false);
	const float new_min_depth = std::max(env<float>("spacewarp_min_depth_m").value_or(default_min_depth_m), 0.0f);
	const float new_depth_scale = std::clamp(env<float>("spacewarp_depth_scale").value_or(1.0f), 0.01f, 100.0f);
	const bool new_residual = env<bool>("spacewarp_residual").value_or(true);
	const float new_residual_scale = std::clamp(env<float>("spacewarp_residual_scale").value_or(1.0f), -4.0f, 4.0f);
	const uint32_t new_app_delta_mode = std::min(env<uint32_t>("spacewarp_app_delta_mode").value_or(1u), 3u);
	const bool new_gpu_boost = env<bool>("spacewarp_gpu_boost").value_or(true);
	const bool new_overlay_mask = env<bool>("spacewarp_overlay_mask").value_or(true);
	const bool new_hands = env<bool>("spacewarp_hands").value_or(true);
	const float new_hand_radius = std::clamp(env<float>("spacewarp_hand_radius").value_or(1.0f), 0.25f, 3.0f);

	if (new_enabled != live_enabled_ or
	    new_mv_flip != live_mv_flip_ or
	    new_const_depth != live_const_depth_m_ or
	    new_near_z != live_near_z_ or
	    new_far_z != live_far_z_ or
	    new_force_skip != live_force_skip_ or
	    new_force_const_depth != live_force_const_depth_ or
	    new_min_depth != live_min_depth_m_ or
	    new_depth_scale != live_depth_scale_ or
	    new_residual != live_residual_ or
	    new_residual_scale != live_residual_scale_ or
	    new_app_delta_mode != live_app_delta_mode_ or
	    new_gpu_boost != live_gpu_boost_ or
	    new_overlay_mask != live_overlay_mask_ or
	    new_hands != live_hands_ or
	    new_hand_radius != live_hand_radius_)
	{
		spdlog::info("XR_FB_space_warp live config update: enabled={}, mv_flip={}, const_depth_m={:.3f}, nearZ={:.3f}, farZ={:.1f}, force_skip={}, force_const_depth={}, min_depth_m={:.3f}, depth_scale={:.3f}",
		             new_enabled,
		             new_mv_flip,
		             new_const_depth,
		             new_near_z,
		             new_far_z,
		             new_force_skip,
		             new_force_const_depth,
		             new_min_depth,
		             new_depth_scale);
		spdlog::info("XR_FB_space_warp live config update: residual={}, residual_scale={:.2f}, app_delta_mode={}, gpu_boost={}, overlay_mask={}, hands={}, hand_radius={:.2f}",
		             new_residual,
		             new_residual_scale,
		             new_app_delta_mode,
		             new_gpu_boost,
		             new_overlay_mask,
		             new_hands,
		             new_hand_radius);
		live_residual_ = new_residual;
		live_residual_scale_ = new_residual_scale;
		live_app_delta_mode_ = new_app_delta_mode;
		live_gpu_boost_ = new_gpu_boost;
		live_overlay_mask_ = new_overlay_mask;
		live_hands_ = new_hands;
		live_hand_radius_ = new_hand_radius;
		live_force_const_depth_ = new_force_const_depth;
		live_min_depth_m_ = new_min_depth;
		live_depth_scale_ = new_depth_scale;
		live_enabled_ = new_enabled;
		live_mv_flip_ = new_mv_flip;
		live_const_depth_m_ = new_const_depth;
		live_near_z_ = new_near_z;
		live_far_z_ = new_far_z;
		live_force_skip_ = new_force_skip;
	}
#endif
}

void stream_spacewarp::reset_history()
{
	history.valid = false;
	history.hands = {};
	history.overlays.clear();
}

stream_spacewarp::acquired_frame stream_spacewarp::acquire()
{
	acquired_frame frame;
	frame.owner = this;
	try
	{
		frame.mv_index_ = mv_swapchain.acquire();
		frame.mv_acquired_ = true;

		frame.depth_index_ = depth_swapchain.acquire();
		frame.depth_acquired_ = true;

		mv_swapchain.wait();
		depth_swapchain.wait();
	}
	catch (...)
	{
		frame.release();
		throw;
	}
	return frame;
}

stream_spacewarp::depth_input stream_spacewarp::select_depth(const wivrn::decoded_depth_frame * frame, bool depth_stream_active) const
{
	depth_input d{};
	d.const_depth_m = live_const_depth_m_;

	// Stage 1 calibration mode, or no real-depth pipeline: plain constant depth
	if (live_force_const_depth_ or not depth_path_available_)
		return d;

	if (frame)
	{
		const size_t expected = size_t(frame->width) * frame->height * view_count;
		if (frame->valid and frame->width > 0 and frame->height > 0 and frame->pixels.size() == expected)
		{
			d.mode = frame->depth_format == wivrn::spacewarp_depth_format::d16_log_depth
			                 ? depth_encoding::d16_log_depth
			                 : depth_encoding::d16_unorm_standard;
			d.near_z = frame->near_z;
			d.far_z = frame->far_z;
			// First frame after a depth source change: valid depth, but no usable history
			d.discontinuity = frame->discontinuity();
			d.frame = frame;
		}
		else
		{
			// Discontinuity-only marker (scene cut, invalid depth on the server)
			d.discontinuity = true;
		}
		return d;
	}

	// Missing or late depth: never wait for it, skip synthesis for this frame if depth was expected
	d.discontinuity = depth_stream_active;
	return d;
}

stream_spacewarp::depth_upload_slot & stream_spacewarp::prepare_depth_slot(const wivrn::decoded_depth_frame & frame)
{
	// Same decoded frame as an already uploaded slot: reuse it
	for (auto & slot: depth_slots)
	{
		if (slot.has_content and slot.frame_ptr == &frame and slot.frame_idx == frame.frame_idx and
		    slot.width == frame.width and slot.height == frame.height)
			return slot;
	}

	auto & slot = depth_slots[depth_slot_next];
	depth_slot_next = (depth_slot_next + 1) % depth_slots.size();

	slot.has_content = false;
	slot.pending_copy = false;
	slot.frame_ptr = nullptr;

	const size_t byte_size = size_t(frame.width) * frame.height * view_count * sizeof(uint16_t);

	if (not slot.image or slot.width != frame.width or slot.height != frame.height)
	{
		// Safe to destroy: stream.cpp waited on the fence of the previous submission
		slot.view = nullptr;
		slot.image = image_allocation{};
		slot.staging = buffer_allocation{};
		slot.width = 0;
		slot.height = 0;
		slot.shader_readable = false;

		slot.staging = buffer_allocation(
		        device,
		        vk::BufferCreateInfo{
		                .size = byte_size,
		                .usage = vk::BufferUsageFlagBits::eTransferSrc,
		        },
		        VmaAllocationCreateInfo{
		                .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT,
		                .usage = VMA_MEMORY_USAGE_AUTO,
		        },
		        "spacewarp depth staging");

		slot.image = image_allocation(
		        device,
		        vk::ImageCreateInfo{
		                .imageType = vk::ImageType::e2D,
		                .format = vk::Format::eR16Uint,
		                .extent = {
		                        .width = frame.width,
		                        .height = frame.height,
		                        .depth = 1,
		                },
		                .mipLevels = 1,
		                .arrayLayers = view_count,
		                .samples = vk::SampleCountFlagBits::e1,
		                .tiling = vk::ImageTiling::eOptimal,
		                .usage = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled,
		                .sharingMode = vk::SharingMode::eExclusive,
		                .initialLayout = vk::ImageLayout::eUndefined,
		        },
		        VmaAllocationCreateInfo{
		                .usage = VMA_MEMORY_USAGE_AUTO,
		        },
		        "spacewarp depth image");

		slot.view = vk::raii::ImageView(
		        device,
		        vk::ImageViewCreateInfo{
		                .image = slot.image,
		                .viewType = vk::ImageViewType::e2DArray,
		                .format = vk::Format::eR16Uint,
		                .subresourceRange = {
		                        .aspectMask = vk::ImageAspectFlagBits::eColor,
		                        .baseMipLevel = 0,
		                        .levelCount = 1,
		                        .baseArrayLayer = 0,
		                        .layerCount = view_count,
		                },
		        });

		slot.width = frame.width;
		slot.height = frame.height;
		spdlog::info("XR_FB_space_warp: allocated real-depth upload slot {}x{} x{} layers", frame.width, frame.height, view_count);
	}

	std::memcpy(slot.staging.map(), frame.pixels.data(), byte_size);
	vmaFlushAllocation(vk_allocator::instance(), slot.staging, 0, VK_WHOLE_SIZE);

	slot.frame_idx = frame.frame_idx;
	slot.frame_ptr = &frame;
	slot.has_content = true;
	slot.pending_copy = true;
	return slot;
}

void stream_spacewarp::record_depth_upload(vk::raii::CommandBuffer & cmd, depth_upload_slot & slot, const wivrn::decoded_depth_frame & frame)
{
	if (not slot.pending_copy)
		return;

	const vk::ImageSubresourceRange range{
	        .aspectMask = vk::ImageAspectFlagBits::eColor,
	        .baseMipLevel = 0,
	        .levelCount = 1,
	        .baseArrayLayer = 0,
	        .layerCount = view_count,
	};

	// Previous submission already completed on the fence; use eTopOfPipe so this layout transition
	// and DMA copy never stalls preceding defoveator fragment shader work in the same command buffer.
	cmd.pipelineBarrier(
	        vk::PipelineStageFlagBits::eTopOfPipe,
	        vk::PipelineStageFlagBits::eTransfer,
	        {},
	        {},
	        {},
	        vk::ImageMemoryBarrier{
	                .srcAccessMask = {},
	                .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
	                .oldLayout = vk::ImageLayout::eUndefined,
	                .newLayout = vk::ImageLayout::eTransferDstOptimal,
	                .srcQueueFamilyIndex = vk::QueueFamilyIgnored,
	                .dstQueueFamilyIndex = vk::QueueFamilyIgnored,
	                .image = slot.image,
	                .subresourceRange = range,
	        });

	// Tightly packed planar [Eye0][Eye1]: layer stride = width * height texels
	cmd.copyBufferToImage(
	        slot.staging,
	        slot.image,
	        vk::ImageLayout::eTransferDstOptimal,
	        vk::BufferImageCopy{
	                .bufferOffset = 0,
	                .bufferRowLength = 0,
	                .bufferImageHeight = 0,
	                .imageSubresource = {
	                        .aspectMask = vk::ImageAspectFlagBits::eColor,
	                        .mipLevel = 0,
	                        .baseArrayLayer = 0,
	                        .layerCount = view_count,
	                },
	                .imageOffset = {0, 0, 0},
	                .imageExtent = {
	                        .width = frame.width,
	                        .height = frame.height,
	                        .depth = 1,
	                },
	        });

	cmd.pipelineBarrier(
	        vk::PipelineStageFlagBits::eTransfer,
	        vk::PipelineStageFlagBits::eFragmentShader,
	        {},
	        {},
	        {},
	        vk::ImageMemoryBarrier{
	                .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
	                .dstAccessMask = vk::AccessFlagBits::eShaderRead,
	                .oldLayout = vk::ImageLayout::eTransferDstOptimal,
	                .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
	                .srcQueueFamilyIndex = vk::QueueFamilyIgnored,
	                .dstQueueFamilyIndex = vk::QueueFamilyIgnored,
	                .image = slot.image,
	                .subresourceRange = range,
	        });

	slot.pending_copy = false;
	slot.shader_readable = true;
}

void stream_spacewarp::allocate_flow_slot(flow_upload_slot & slot, uint16_t width, uint16_t height)
{
	// Safe to destroy: stream.cpp waited on the fence of the previous submission
	slot.view = nullptr;
	slot.image = image_allocation{};
	slot.staging = buffer_allocation{};
	slot.width = 0;
	slot.height = 0;
	slot.pending_copy = false;

	slot.staging = buffer_allocation(
	        device,
	        vk::BufferCreateInfo{
	                .size = size_t(width) * height * view_count * 2,
	                .usage = vk::BufferUsageFlagBits::eTransferSrc,
	        },
	        VmaAllocationCreateInfo{
	                .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT,
	                .usage = VMA_MEMORY_USAGE_AUTO,
	        },
	        "spacewarp residual staging");

	slot.image = image_allocation(
	        device,
	        vk::ImageCreateInfo{
	                .imageType = vk::ImageType::e2D,
	                .format = vk::Format::eR8G8Snorm,
	                .extent = {.width = width, .height = height, .depth = 1},
	                .mipLevels = 1,
	                .arrayLayers = view_count,
	                .samples = vk::SampleCountFlagBits::e1,
	                .tiling = vk::ImageTiling::eOptimal,
	                .usage = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled,
	                .sharingMode = vk::SharingMode::eExclusive,
	                .initialLayout = vk::ImageLayout::eUndefined,
	        },
	        VmaAllocationCreateInfo{
	                .usage = VMA_MEMORY_USAGE_AUTO,
	        },
	        "spacewarp residual image");

	slot.view = vk::raii::ImageView(
	        device,
	        vk::ImageViewCreateInfo{
	                .image = slot.image,
	                .viewType = vk::ImageViewType::e2DArray,
	                .format = vk::Format::eR8G8Snorm,
	                .subresourceRange = {
	                        .aspectMask = vk::ImageAspectFlagBits::eColor,
	                        .baseMipLevel = 0,
	                        .levelCount = 1,
	                        .baseArrayLayer = 0,
	                        .layerCount = view_count,
	                },
	        });
	slot.width = width;
	slot.height = height;
}

stream_spacewarp::flow_upload_slot & stream_spacewarp::prepare_flow_slot(const wivrn::decoded_flow_frame & frame)
{
	auto & slot = flow_slots[flow_slot_next];
	flow_slot_next = (flow_slot_next + 1) % flow_slots.size();

	if (not slot.image or slot.width != frame.width or slot.height != frame.height)
	{
		allocate_flow_slot(slot, frame.width, frame.height);
		spdlog::info("XR_FB_space_warp: allocated residual upload slot {}x{} x{} layers", frame.width, frame.height, view_count);
	}

	// int8 [eye][row][col][x, y] is exactly the 2-layer R8G8 layout
	std::memcpy(slot.staging.map(), frame.data.data(), frame.data.size());
	vmaFlushAllocation(vk_allocator::instance(), slot.staging, 0, VK_WHOLE_SIZE);
	slot.pending_copy = true;
	return slot;
}

void stream_spacewarp::record_flow_upload(vk::raii::CommandBuffer & cmd, flow_upload_slot & slot, bool clear)
{
	if (not slot.pending_copy and not clear)
		return;

	const vk::ImageSubresourceRange range{
	        .aspectMask = vk::ImageAspectFlagBits::eColor,
	        .baseMipLevel = 0,
	        .levelCount = 1,
	        .baseArrayLayer = 0,
	        .layerCount = view_count,
	};

	cmd.pipelineBarrier(
	        vk::PipelineStageFlagBits::eTopOfPipe,
	        vk::PipelineStageFlagBits::eTransfer,
	        {},
	        {},
	        {},
	        vk::ImageMemoryBarrier{
	                .srcAccessMask = {},
	                .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
	                .oldLayout = vk::ImageLayout::eUndefined,
	                .newLayout = vk::ImageLayout::eTransferDstOptimal,
	                .srcQueueFamilyIndex = vk::QueueFamilyIgnored,
	                .dstQueueFamilyIndex = vk::QueueFamilyIgnored,
	                .image = slot.image,
	                .subresourceRange = range,
	        });

	if (clear)
	{
		cmd.clearColorImage(slot.image, vk::ImageLayout::eTransferDstOptimal, vk::ClearColorValue{std::array<float, 4>{0, 0, 0, 0}}, range);
	}
	else
	{
		cmd.copyBufferToImage(
		        slot.staging,
		        slot.image,
		        vk::ImageLayout::eTransferDstOptimal,
		        vk::BufferImageCopy{
		                .bufferOffset = 0,
		                .bufferRowLength = 0,
		                .bufferImageHeight = 0,
		                .imageSubresource = {
		                        .aspectMask = vk::ImageAspectFlagBits::eColor,
		                        .mipLevel = 0,
		                        .baseArrayLayer = 0,
		                        .layerCount = view_count,
		                },
		                .imageOffset = {0, 0, 0},
		                .imageExtent = {.width = slot.width, .height = slot.height, .depth = 1},
		        });
	}

	cmd.pipelineBarrier(
	        vk::PipelineStageFlagBits::eTransfer,
	        vk::PipelineStageFlagBits::eFragmentShader,
	        {},
	        {},
	        {},
	        vk::ImageMemoryBarrier{
	                .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
	                .dstAccessMask = vk::AccessFlagBits::eShaderRead,
	                .oldLayout = vk::ImageLayout::eTransferDstOptimal,
	                .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
	                .srcQueueFamilyIndex = vk::QueueFamilyIgnored,
	                .dstQueueFamilyIndex = vk::QueueFamilyIgnored,
	                .image = slot.image,
	                .subresourceRange = range,
	        });
	slot.pending_copy = false;
}

vk::Framebuffer stream_spacewarp::get_framebuffer(int mv_idx, int depth_idx)
{
	const size_t depth_count = depth_swapchain.images().size();
	const size_t fb_idx = static_cast<size_t>(mv_idx) * depth_count + static_cast<size_t>(depth_idx);
	auto & fb = framebuffers[fb_idx];
	if (not *fb)
	{
		std::array attachments{
		        *mv_image_views[static_cast<size_t>(mv_idx)],
		        *depth_image_views[static_cast<size_t>(depth_idx)],
		};
		vk::FramebufferCreateInfo fb_info{
		        .renderPass = *renderpass,
		        .attachmentCount = static_cast<uint32_t>(attachments.size()),
		        .pAttachments = attachments.data(),
		        .width = static_cast<uint32_t>(mv_extent.width),
		        .height = static_cast<uint32_t>(mv_extent.height),
		        .layers = 1, // Multiview uses layers = 1 with 2-layer e2DArray attachments
		};
		fb = vk::raii::Framebuffer(device, fb_info);
	}
	return *fb;
}

std::array<XrCompositionLayerSpaceWarpInfoFB, stream_spacewarp::view_count> stream_spacewarp::record(
        vk::raii::CommandBuffer & cmd,
        const acquired_frame & acquired,
        const frame_input & input)
{
	assert(acquired.mv_index() >= 0 and static_cast<size_t>(acquired.mv_index()) < mv_swapchain.images().size());
	assert(acquired.depth_index() >= 0 and static_cast<size_t>(acquired.depth_index()) < depth_swapchain.images().size());

	// 1. Validate real depth availability (CPU metadata only; defer staging memcpy until after frame_skip check)
	const wivrn::decoded_depth_frame * real_depth = nullptr;
	if (input.depth.mode != depth_encoding::constant_meters and depth_path_available_ and input.depth.frame)
	{
		const auto & f = *input.depth.frame;
		if (f.valid and f.width > 0 and f.height > 0 and
		    f.pixels.size() == size_t(f.width) * f.height * view_count)
			real_depth = &f;
	}

	depth_encoding logical_depth_mode = real_depth ? input.depth.mode : depth_encoding::constant_meters;
	bool depth_fallback = input.depth.mode != depth_encoding::constant_meters and not real_depth;

	// 2. Validate poses & FOVs and evaluate frame_skip BEFORE doing any CPU->GPU uploads
	const bool poses_valid =
	        input.eye_frames_match and
	        is_pose_valid(input.pose[0]) and is_pose_valid(input.pose[1]) and
	        is_fov_valid(input.fov[0]) and is_fov_valid(input.fov[1]) and
	        (not input.app_delta or is_pose_valid(input.app_delta->pose));

	bool frame_skip = false;
	bool update_history = false;
	skip_reason reason = skip_reason::none;

	if (not poses_valid)
	{
		frame_skip = true;
		reason = skip_reason::invalid_poses;
		history.valid = false; // Never poison history with invalid data
	}
	else if (input.repeated_frame or (history.valid and input.frame_index == history.frame_index))
	{
		// Duplicate video frame -> skip synthesis, preserve last unique history
		frame_skip = true;
		reason = skip_reason::repeated;
		update_history = false;
	}
	else
	{
		update_history = true;

		if (not history.valid)
		{
			frame_skip = true;
			reason = skip_reason::first_frame;
		}
		else if (input.external_discontinuity)
		{
			frame_skip = true;
			reason = skip_reason::ext_disc;
		}
		else if (input.depth.discontinuity)
		{
			frame_skip = true;
			reason = skip_reason::depth_disc;
		}
		else if (depth_fallback)
		{
			frame_skip = true;
			reason = skip_reason::depth_fallback;
		}
		else if (live_force_skip_)
		{
			frame_skip = true;
			reason = skip_reason::force_skip;
		}
		else if (logical_depth_mode != history.depth_mode or
		         input.cropped != history.cropped or
		         input.use_alpha != history.use_alpha or
		         std::abs(input.height_offset - history.height_offset) > 1e-4f)
		{
			frame_skip = true;
			reason = skip_reason::config_change;
		}
		else
		{
			// Check monotonicity & index gap.
			// Allow a 1-ID server skip (gap == 2) only when display dt is a single normal step
			// and app_delta (if present) still references history.frame_index.
			if (input.frame_index <= history.frame_index)
			{
				frame_skip = true;
				reason = skip_reason::idx_gap;
			}
			else if (input.frame_index - history.frame_index > 1)
			{
				const XrDuration single_step_max =
				        (input.predicted_display_period > 0)
				                ? input.predicted_display_period * std::max<uint32_t>(1u, input.fps_divider) * 3 / 2
				                : 0;
				const XrDuration dt = (history.display_time > 0) ? (input.predicted_display_time - history.display_time) : 0;
				const bool single_step_ok =
				        (input.frame_index - history.frame_index == 2) and
				        single_step_max > 0 and dt > 0 and dt <= single_step_max and
				        (not input.app_delta or input.app_delta->prev_frame_idx == history.frame_index);
				if (not single_step_ok)
				{
					frame_skip = true;
					reason = skip_reason::idx_gap;
				}
			}

			if (not frame_skip and input.predicted_display_period > 0 and history.display_time > 0)
			{
				const XrDuration max_dt = input.predicted_display_period * std::max<uint32_t>(1u, input.fps_divider) * 5 / 2;
				const XrDuration dt = input.predicted_display_time - history.display_time;
				if (dt <= 0 or dt > max_dt)
				{
					frame_skip = true;
					reason = skip_reason::dt_jump;
				}
			}

			if (not frame_skip and
			    (pose_jump_exceeded(history.pose[0], input.pose[0]) or
			     pose_jump_exceeded(history.pose[1], input.pose[1])))
			{
				frame_skip = true;
				reason = skip_reason::pose_jump;
			}
		}
	}

	const XrPosef identity_pose{
	        .orientation = {0.0f, 0.0f, 0.0f, 1.0f},
	        .position = {0.0f, 0.0f, 0.0f},
	};
	XrPosef effective_mv_delta = identity_pose;
	XrPosef effective_xr_delta = identity_pose;
	last_app_delta_status_ = app_delta_status::not_applicable;
	if (not frame_skip)
	{
		if (live_app_delta_mode_ == 0)
		{
			last_app_delta_status_ = app_delta_status::off;
		}
		else if (not input.app_delta)
		{
			last_app_delta_status_ = app_delta_status::none;
		}
		else if (input.app_delta->prev_frame_idx != history.frame_index)
		{
			last_app_delta_status_ = app_delta_status::mismatch;
			frame_skip = true;
			reason = skip_reason::delta_mismatch;
		}
		else if (app_delta_jump_exceeded(input.app_delta->pose))
		{
			last_app_delta_status_ = app_delta_status::rejected;
			frame_skip = true;
			reason = skip_reason::delta_rejected;
		}
		else
		{
			last_app_delta_status_ = app_delta_status::used;
			effective_mv_delta = input.app_delta->pose;
			switch (live_app_delta_mode_)
			{
				case 1:
					effective_xr_delta = effective_mv_delta;
					break;
				case 2:
					effective_xr_delta = identity_pose;
					break;
				case 3:
					effective_xr_delta = invert_pose(effective_mv_delta);
					break;
				default:
					effective_xr_delta = effective_mv_delta;
					break;
			}
		}
	}
	last_skip_reason_ = reason;

	// 3. Only prepare/upload real depth & residual flow when NOT skipping synthesis!
	// When frame_skip == true, we skip memcpy + GPU copy and bind pipeline_const (zero gl_FragDepth).
	depth_upload_slot * depth_slot = nullptr;
	if (not frame_skip and real_depth)
	{
		try
		{
			depth_slot = &prepare_depth_slot(*real_depth);
		}
		catch (std::exception & e)
		{
			spdlog::error("XR_FB_space_warp: real-depth upload failed, using constant depth from now on: {}", e.what());
			depth_path_available_ = false;
			real_depth = nullptr;
			logical_depth_mode = depth_encoding::constant_meters;
			frame_skip = true;
			last_skip_reason_ = skip_reason::depth_fallback;
			last_app_delta_status_ = app_delta_status::not_applicable;
			effective_mv_delta = identity_pose;
			effective_xr_delta = identity_pose;
		}
	}

	const bool use_real_depth_gpu = (not frame_skip) and (depth_slot != nullptr);

	// Sanitize depth bounds for the OpenXR Standard-Z depth swapchain (0 < out_near_z < out_far_z).
	std::array<float, view_count> cur_near_z{};
	std::array<float, view_count> cur_far_z{};
	const float min_out_near = (depth_format_ == vk::Format::eD16Unorm) ? 0.05f : 0.02f;
	const float default_near = std::clamp(live_near_z_, min_out_near, 10.0f);
	const float default_far = std::max(live_far_z_, default_near * 2.0f);
	const float const_depth_m = live_const_depth_m_;

	for (uint32_t v = 0; v < view_count; ++v)
	{
		float zn = (logical_depth_mode == depth_encoding::constant_meters) ? default_near : input.depth.near_z[v];
		float zf = (logical_depth_mode == depth_encoding::constant_meters) ? default_far : input.depth.far_z[v];
		if (not std::isfinite(zn) or zn <= 0.0f)
			zn = default_near;
		if (not std::isfinite(zf) or zf <= zn)
			zf = std::max(default_far, zn * 2.0f);
		zn = std::clamp(zn, min_out_near, 10.0f);
		zf = std::max(zf, zn * 2.0f);
		if (depth_format_ == vk::Format::eD16Unorm)
			zf = std::min(zf, 100.0f);
		cur_near_z[v] = zn;
		cur_far_z[v] = zf;
	}

	// Stage 4b.2 residual motion: only on top of real depth when not skipping
	const wivrn::decoded_flow_frame * flow = nullptr;
	if (not use_real_depth_gpu or not flow_dummy.image)
		last_flow_status_ = flow_status::not_applicable;
	else if (not live_residual_)
		last_flow_status_ = flow_status::off;
	else if (not input.flow or input.flow->frame_idx != input.frame_index or
	         input.flow->data.size() != size_t(input.flow->width) * input.flow->height * view_count * 2)
		last_flow_status_ = flow_status::missing;
	else if (input.flow->prev_frame_idx != history.frame_index)
		last_flow_status_ = flow_status::mismatch;
	else
	{
		flow = input.flow;
		last_flow_status_ = flow_status::used;
	}

	flow_upload_slot * flow_slot = nullptr;
	if (flow)
	{
		try
		{
			flow_slot = &prepare_flow_slot(*flow);
		}
		catch (std::exception & e)
		{
			spdlog::error("XR_FB_space_warp: residual upload failed: {}", e.what());
			flow = nullptr;
			last_flow_status_ = flow_status::missing;
		}
	}

	// 4. Build multiview frame UBO (per-eye transforms, precomputed depth decode, controller hands)
	const glm::vec3 mv_scale = compute_mv_scale(live_mv_flip_);
	const bool identity_delta = is_identity_pose(effective_mv_delta);
	const glm::dmat4 delta_mat = identity_delta ? glm::dmat4(1.0) : pose_to_dmat4(effective_mv_delta);

	std::array<glm::dmat4, view_count> cur_proj{};
	std::array<glm::dmat4, view_count> prev_proj{};
	std::array<glm::dmat4, view_count> cur_eye_world{};
	std::array<glm::dmat4, view_count> cur_eye_view{};
	std::array<glm::dmat4, view_count> prev_eye_view{};

	if (poses_valid)
	{
		for (uint32_t v = 0; v < view_count; ++v)
		{
			cur_proj[v] = spacewarp_projection_matrix(input.fov[v], double(cur_near_z[v]), double(cur_far_z[v]));
			cur_eye_world[v] = pose_to_dmat4(input.pose[v]);
			cur_eye_view[v] = pose_to_view_dmat4(input.pose[v]);
			if (not frame_skip)
			{
				prev_proj[v] = spacewarp_projection_matrix(history.fov[v], double(history.near_z[v]), double(history.far_z[v]));
				prev_eye_view[v] = pose_to_view_dmat4(history.pose[v]);
			}
		}
	}

	spacewarp_frame_ubo frame_ubo{};
	frame_ubo.mv_scale = glm::vec4(mv_scale, 0.0f);
	if (use_real_depth_gpu)
	{
		frame_ubo.tex_params.x = float(real_depth->width);
		frame_ubo.tex_params.y = float(real_depth->height);
		if (flow)
		{
			frame_ubo.tex_params.z = float(flow->luma_width) / (8.0f * float(flow->width));
			frame_ubo.tex_params.w = float(flow->luma_height) / (8.0f * float(flow->height));
			frame_ubo.residual_and_hand_xy.x = flow->ndc_step[0] * (127.0f * live_residual_scale_);
			frame_ubo.residual_and_hand_xy.y = flow->ndc_step[1] * (127.0f * live_residual_scale_);
		}
	}

	// Controller-pose-driven 3D depth-gated hand motion vectors (only active with real depth & valid hand history)
	uint32_t active_hand_mask = 0u;
	uint32_t active_hands_count = 0u;
	const glm::dvec3 hand_center(0.0, 0.0, -0.01);
	const glm::dvec3 hand_radii = glm::dvec3(0.13, 0.13, 0.17) * double(live_hand_radius_);
	frame_ubo.residual_and_hand_xy.z = float(hand_center.x);
	frame_ubo.residual_and_hand_xy.w = float(hand_center.y);
	frame_ubo.hand_inv_r2_and_cz = glm::vec4(
	        float(1.0 / (hand_radii.x * hand_radii.x)),
	        float(1.0 / (hand_radii.y * hand_radii.y)),
	        float(1.0 / (hand_radii.z * hand_radii.z)),
	        float(hand_center.z));

	std::array<glm::dmat4, 2> cur_hand_world{};
	std::array<glm::dmat4, 2> cur_hand_inv{};
	std::array<glm::dmat4, 2> prev_hand_world{};
	if (use_real_depth_gpu and live_hands_ and history.valid)
	{
		for (uint32_t h = 0; h < 2; ++h)
		{
			if (not input.hands[h] or not history.hands[h])
				continue;
			if (not is_pose_valid(*input.hands[h]) or not is_pose_valid(*history.hands[h]))
				continue;
			// Per-hand tracking jump guard (never triggers full-frame FRAME_SKIP)
			if (pose_jump_exceeded(*history.hands[h], *input.hands[h], 0.6, 60.0))
				continue;
			cur_hand_world[h] = pose_to_dmat4(*input.hands[h]);
			cur_hand_inv[h] = pose_to_view_dmat4(*input.hands[h]);
			prev_hand_world[h] = pose_to_dmat4(*history.hands[h]);
			active_hand_mask |= (1u << h);
			++active_hands_count;
		}
	}
	last_active_hands_ = active_hands_count;

	frame_ubo.control = glm::uvec4(
	        use_real_depth_gpu ? static_cast<uint32_t>(logical_depth_mode) : 0u,
	        frame_skip ? 1u : 0u,
	        active_hand_mask,
	        0u);

	for (uint32_t view = 0; view < view_count; ++view)
	{
		auto & eye = frame_ubo.eyes[view];
		const float zn = cur_near_z[view];
		const float zf = cur_far_z[view];

		eye.prev_clip_from_cur_view = glm::mat4(1.0f);
		if (not frame_skip)
		{
			glm::dmat4 prev_view_from_cur_view(1.0);
			if (identity_delta)
			{
				const glm::dquat q_prev_inv = glm::conjugate(to_dquat(history.pose[view].orientation));
				const glm::dquat q_rel = q_prev_inv * to_dquat(input.pose[view].orientation);
				const glm::dvec3 t_rel = q_prev_inv * (to_dvec3(input.pose[view].position) - to_dvec3(history.pose[view].position));
				prev_view_from_cur_view = glm::mat4_cast(q_rel);
				prev_view_from_cur_view[3] = glm::dvec4(t_rel, 1.0);
			}
			else
			{
				prev_view_from_cur_view = prev_eye_view[view] * delta_mat * cur_eye_world[view];
			}
			eye.prev_clip_from_cur_view = glm::mat4(prev_proj[view] * prev_view_from_cur_view);
		}

		eye.cur_tan_lr_tb = poses_valid
		                            ? glm::vec4(
		                                      std::tan(input.fov[view].angleLeft),
		                                      std::tan(input.fov[view].angleRight),
		                                      std::tan(input.fov[view].angleUp),
		                                      std::tan(input.fov[view].angleDown))
		                            : glm::vec4(-1.0f, 1.0f, 1.0f, -1.0f);

		if (use_real_depth_gpu)
		{
			const float enc_zn = real_depth->near_z[view] * live_depth_scale_;
			const float enc_zf = real_depth->far_z[view] * live_depth_scale_;
			const float inv_span = 1.0f / std::max(zf - zn, 1e-6f);
			eye.depth_params = glm::vec4(zn, zf, enc_zn, enc_zf);
			eye.depth_precomp = glm::vec4(
			        std::log2(std::max(enc_zf / std::max(enc_zn, 1e-6f), 1.0001f)) / 65535.0f,
			        zf * inv_span,
			        (zf * zn) * inv_span,
			        std::max(zn, live_min_depth_m_));
		}
		else
		{
			const float clamped_const_d = std::clamp(const_depth_m, zn, zf);
			const float const_ndc_z =
			        std::clamp((zf * (clamped_const_d - zn)) / (clamped_const_d * (zf - zn)), 0.0f, 1.0f);
			eye.depth_params = glm::vec4(zn, zf, clamped_const_d, const_ndc_z);
			eye.depth_precomp = glm::vec4(0.0f);
		}

		for (uint32_t h = 0; h < 2; ++h)
		{
			if ((active_hand_mask & (1u << h)) != 0u)
			{
				const glm::dmat4 cur_hand_from_view = cur_hand_inv[h] * cur_eye_world[view];
				const glm::dmat4 cur_view_from_hand = cur_eye_view[view] * cur_hand_world[h];
				// AppSpace cancels between E_prev and H_prev: rigid motion is pure controller-in-OpenXR motion
				const glm::dmat4 prev_view_from_cur_view_h = prev_eye_view[view] * prev_hand_world[h] * cur_hand_from_view;
				eye.hand_uv_aabb[h] = project_hand_uv_aabb(cur_view_from_hand, cur_proj[view], hand_center, hand_radii);
				eye.cur_hand_from_cur_view[h] = glm::mat4(cur_hand_from_view);
				eye.prev_clip_from_cur_view_hand[h] = glm::mat4(prev_proj[view] * prev_view_from_cur_view_h);
			}
			else
			{
				eye.hand_uv_aabb[h] = glm::vec4(2.0f, 2.0f, -1.0f, -1.0f);
				eye.cur_hand_from_cur_view[h] = glm::mat4(1.0f);
				eye.prev_clip_from_cur_view_hand[h] = glm::mat4(1.0f);
			}
		}
	}

	// 5. Build 3D overlay UBO (stationarity-preserving head-only / tracked-overlay MV, no app_delta!)
	uint32_t overlay_count = 0;
	spacewarp_overlay_ubo overlay_ubo{};
	overlay_ubo.mv_scale = glm::vec4(mv_scale, 0.0f);

	if (not frame_skip and live_overlay_mask_ and not input.overlays.empty() and poses_valid)
	{
		using overlay_t = wivrn::to_headset::spacewarp_data_shard::overlay_t;
		const glm::dmat4 head_cur = pose_to_dmat4(midpoint_pose(input.pose[0], input.pose[1]));
		const glm::dmat4 head_prev = pose_to_dmat4(midpoint_pose(history.pose[0], history.pose[1]));

		std::array<bool, wivrn::to_headset::spacewarp_data_shard::max_overlays> prev_used{};
		const size_t n_in = std::min(input.overlays.size(), wivrn::to_headset::spacewarp_data_shard::max_overlays);

		for (size_t oi = 0; oi < n_in; ++oi)
		{
			const auto & ov = input.overlays[oi];
			if (not is_pose_valid(ov.pose))
				continue;

			uint32_t eye_mask = 0u;
			if (ov.flags & overlay_t::flag_eye_left)
				eye_mask |= 1u;
			if (ov.flags & overlay_t::flag_eye_right)
				eye_mask |= 2u;
			if (eye_mask == 0u)
				continue;

			glm::vec4 geom_params(0.0f);
			if (ov.kind == overlay_t::kind_t::quad)
			{
				if (ov.params[0] <= 0.0f or ov.params[1] <= 0.0f)
					continue;
				geom_params = glm::vec4(ov.params[0], ov.params[1], 0.0f, 0.0f);
			}
			else
			{
				if (ov.params[0] <= 0.0f or ov.params[1] <= 0.0f or ov.params[2] <= 0.0f)
					continue;
				const float half_h = 0.5f * ov.params[0] * ov.params[1] / ov.params[2];
				geom_params = glm::vec4(ov.params[0], ov.params[1], half_h, 0.0f);
			}

			// Match against previous frame's overlays to also handle smoothly dragged overlays;
			// stationary overlays match with zero delta, newly spawned overlays default to stationary (O_prev = O_cur).
			XrPosef prev_pose = ov.pose;
			double best_dist = 0.5;
			int best_prev = -1;
			const size_t n_prev = std::min(history.overlays.size(), prev_used.size());
			for (size_t pi = 0; pi < n_prev; ++pi)
			{
				if (prev_used[pi])
					continue;
				const auto & pov = history.overlays[pi];
				if (pov.kind != ov.kind or pov.flags != ov.flags)
					continue;
				const float p0_diff = std::abs(pov.params[0] - ov.params[0]);
				const float p1_diff = std::abs(pov.params[1] - ov.params[1]);
				if (p0_diff > 0.05f * std::max(ov.params[0], 1e-3f) or
				    p1_diff > 0.05f * std::max(ov.params[1], 1e-3f))
					continue;
				if (pose_jump_exceeded(pov.pose, ov.pose, 0.5, 45.0))
					continue;
				const double dist = glm::length(to_dvec3(ov.pose.position) - to_dvec3(pov.pose.position));
				if (dist < best_dist)
				{
					best_dist = dist;
					best_prev = int(pi);
				}
			}
			if (best_prev >= 0)
			{
				prev_used[size_t(best_prev)] = true;
				prev_pose = history.overlays[size_t(best_prev)].pose;
			}

			const glm::dmat4 cur_model = pose_to_dmat4(ov.pose);
			const glm::dmat4 prev_model = pose_to_dmat4(prev_pose);
			const bool view_space = (ov.flags & overlay_t::flag_view_space) != 0;

			auto & dst = overlay_ubo.entries[overlay_count++];
			for (uint32_t v = 0; v < view_count; ++v)
			{
				const glm::dmat4 cur_v_from_l = view_space ? (cur_eye_view[v] * head_cur * cur_model) : (cur_eye_view[v] * cur_model);
				const glm::dmat4 prev_v_from_l = view_space ? (prev_eye_view[v] * head_prev * prev_model) : (prev_eye_view[v] * prev_model);
				dst.cur_clip_from_local[v] = glm::mat4(cur_proj[v] * cur_v_from_l);
				dst.prev_clip_from_local[v] = glm::mat4(prev_proj[v] * prev_v_from_l);
			}
			dst.geom_params = geom_params;
			dst.meta = glm::uvec4(
			        ov.kind == overlay_t::kind_t::quad ? 0u : 1u,
			        eye_mask,
			        kCylinderSegments,
			        0u);
		}
	}
	last_overlay_count_ = overlay_count;

	// Upload frame UBO (+ overlay UBO if needed) into double-buffered host-visible buffer
	auto & ubo_buf = ubo_slots[ubo_slot_next];
	ubo_slot_next = (ubo_slot_next + 1) % ubo_slots.size();
	auto * ubo_ptr = static_cast<uint8_t *>(ubo_buf.map());
	std::memcpy(ubo_ptr, &frame_ubo, sizeof(frame_ubo));
	vk::DeviceSize flush_bytes = sizeof(frame_ubo);
	if (overlay_count > 0)
	{
		const size_t ov_bytes = offsetof(spacewarp_overlay_ubo, entries) + overlay_count * sizeof(spacewarp_overlay_entry_ubo);
		std::memcpy(ubo_ptr + overlay_ubo_offset_, &overlay_ubo, ov_bytes);
		flush_bytes = overlay_ubo_offset_ + ov_bytes;
	}
	vmaFlushAllocation(vk_allocator::instance(), ubo_buf, 0, flush_bytes);

	// Resolve multiview framebuffer before recording any commands into `cmd`
	const vk::Framebuffer fb = get_framebuffer(acquired.mv_index(), acquired.depth_index());

	// Real-depth staging -> image copy + barriers (only when not skipping)
	if (use_real_depth_gpu)
	{
		record_depth_upload(cmd, *depth_slot, *real_depth);
		if (not flow_dummy_ready and flow_dummy.image)
		{
			record_flow_upload(cmd, flow_dummy, true);
			flow_dummy_ready = true;
		}
		if (flow_slot)
			record_flow_upload(cmd, *flow_slot, false);
	}

	const vk::DescriptorBufferInfo frame_ubo_info{
	        .buffer = ubo_buf,
	        .offset = 0,
	        .range = sizeof(spacewarp_frame_ubo),
	};

	const vk::RenderPassBeginInfo rp_begin{
	        .renderPass = *renderpass,
	        .framebuffer = fb,
	        .renderArea = {
	                .offset = {0, 0},
	                .extent = {
	                        .width = static_cast<uint32_t>(mv_extent.width),
	                        .height = static_cast<uint32_t>(mv_extent.height),
	                },
	        },
	};

	// Single multiview RenderPass covering BOTH eyes (1 beginRenderPass / endRenderPass!)
	cmd.beginRenderPass(rp_begin, vk::SubpassContents::eInline);

	if (use_real_depth_gpu)
	{
		const vk::DescriptorImageInfo depth_image_info{
		        .sampler = *depth_rx_sampler,
		        .imageView = *depth_slot->view,
		        .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
		};
		const vk::DescriptorImageInfo flow_image_info{
		        .sampler = *flow_sampler,
		        .imageView = flow_slot ? *flow_slot->view : *flow_dummy.view,
		        .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
		};
		cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, *pipeline_depth);
		cmd.pushDescriptorSetKHR(
		        vk::PipelineBindPoint::eGraphics,
		        *pipeline_layout_depth,
		        0,
		        std::array{
		                vk::WriteDescriptorSet{
		                        .dstBinding = 0,
		                        .dstArrayElement = 0,
		                        .descriptorCount = 1,
		                        .descriptorType = vk::DescriptorType::eUniformBuffer,
		                        .pBufferInfo = &frame_ubo_info,
		                },
		                vk::WriteDescriptorSet{
		                        .dstBinding = 1,
		                        .dstArrayElement = 0,
		                        .descriptorCount = 1,
		                        .descriptorType = vk::DescriptorType::eCombinedImageSampler,
		                        .pImageInfo = &depth_image_info,
		                },
		                vk::WriteDescriptorSet{
		                        .dstBinding = 2,
		                        .dstArrayElement = 0,
		                        .descriptorCount = 1,
		                        .descriptorType = vk::DescriptorType::eCombinedImageSampler,
		                        .pImageInfo = &flow_image_info,
		                },
		        });
	}
	else
	{
		cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, *pipeline_const);
		cmd.pushDescriptorSetKHR(
		        vk::PipelineBindPoint::eGraphics,
		        *pipeline_layout,
		        0,
		        vk::WriteDescriptorSet{
		                .dstBinding = 0,
		                .dstArrayElement = 0,
		                .descriptorCount = 1,
		                .descriptorType = vk::DescriptorType::eUniformBuffer,
		                .pBufferInfo = &frame_ubo_info,
		        });
	}
	cmd.draw(3, 1, 0, 0);

	// 3D OpenXR overlays (quad/cylinder) drawn in submission order over the projection layer
	if (overlay_count > 0)
	{
		const vk::DescriptorBufferInfo ov_ubo_info{
		        .buffer = ubo_buf,
		        .offset = overlay_ubo_offset_,
		        .range = sizeof(spacewarp_overlay_ubo),
		};
		cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, *pipeline_overlay);
		cmd.pushDescriptorSetKHR(
		        vk::PipelineBindPoint::eGraphics,
		        *pipeline_layout_overlay,
		        0,
		        vk::WriteDescriptorSet{
		                .dstBinding = 0,
		                .dstArrayElement = 0,
		                .descriptorCount = 1,
		                .descriptorType = vk::DescriptorType::eUniformBuffer,
		                .pBufferInfo = &ov_ubo_info,
		        });
		for (uint32_t oi = 0; oi < overlay_count; ++oi)
		{
			cmd.pushConstants<uint32_t>(
			        *pipeline_layout_overlay,
			        vk::ShaderStageFlagBits::eVertex,
			        0,
			        oi);
			const uint32_t vert_count = (overlay_ubo.entries[oi].meta.x == 0u) ? 6u : (kCylinderSegments * 6u);
			cmd.draw(vert_count, 1, 0, 0);
		}
	}

	cmd.endRenderPass();

	std::array<XrCompositionLayerSpaceWarpInfoFB, view_count> infos{};
	for (uint32_t view = 0; view < view_count; ++view)
	{
		infos[view] = XrCompositionLayerSpaceWarpInfoFB{
		        .type = XR_TYPE_COMPOSITION_LAYER_SPACE_WARP_INFO_FB,
		        .next = nullptr,
		        .layerFlags = frame_skip ? XR_COMPOSITION_LAYER_SPACE_WARP_INFO_FRAME_SKIP_BIT_FB : 0,
		        .motionVectorSubImage = {
		                .swapchain = mv_swapchain,
		                .imageRect = {
		                        .offset = {0, 0},
		                        .extent = mv_extent,
		                },
		                .imageArrayIndex = view,
		        },
		        .appSpaceDeltaPose = effective_xr_delta,
		        .depthSubImage = {
		                .swapchain = depth_swapchain,
		                .imageRect = {
		                        .offset = {0, 0},
		                        .extent = mv_extent,
		                },
		                .imageArrayIndex = view,
		        },
		        .minDepth = input.depth.min_depth,
		        .maxDepth = input.depth.max_depth,
		        .nearZ = cur_near_z[view],
		        .farZ = cur_far_z[view],
		};
	}

	if (update_history)
	{
		history.valid = true;
		history.frame_index = input.frame_index;
		history.display_time = input.predicted_display_time;
		history.height_offset = input.height_offset;
		history.cropped = input.cropped;
		history.use_alpha = input.use_alpha;
		history.depth_mode = logical_depth_mode;
		history.pose = input.pose;
		history.fov = input.fov;
		history.near_z = cur_near_z;
		history.far_z = cur_far_z;
		history.hands = input.hands;
		history.overlays.assign(input.overlays.begin(), input.overlays.end());
	}

	return infos;
}
