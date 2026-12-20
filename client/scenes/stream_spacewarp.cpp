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
#include <cstring>
#include <glm/glm.hpp>
#include <glm/gtc/packing.hpp>
#include <glm/gtc/quaternion.hpp>
#include <spdlog/spdlog.h>
#include <stdexcept>
#include <utility>
#include <vulkan/vulkan_to_string.hpp>

namespace
{
struct spacewarp_push_constants
{
	glm::mat4 prev_clip_from_cur_view; // offset   0, size 64
	glm::vec4 cur_tan_lr_tb;           // offset  64, size 16: (tan(L), tan(R), tan(U), tan(D))
	glm::vec4 depth_params;            // offset  80, size 16: const: (near_z, far_z, const_depth_m, log2(far_z / near_z)), real: (out_near, out_far, enc_near, enc_far)
	glm::vec4 mv_scale;                // offset  96, size 16: (scale_x, scale_y, scale_z, const_ndc_z), w = 0 for real depth
	uint32_t packed;                   // offset 112, size  4: view_index | depth_mode << 8 | flags << 16 (flags bit 0 = frame_skip)
	uint32_t min_depth_bits;           // offset 116, size  4: float, real-depth floor (m)
	uint32_t residual_scale;           // offset 120, size  4: packHalf2x16(NDC per residual SNORM unit, x / y), 0 = no residual
	uint32_t luma_size;                // offset 124, size  4: residual luma width | height << 16
};
static_assert(sizeof(spacewarp_push_constants) == 128);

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

bool pose_jump_exceeded(const XrPosef & prev, const XrPosef & cur)
{
	const double dist = glm::length(to_dvec3(cur.position) - to_dvec3(prev.position));
	if (dist > 0.5)
		return true;

	const double dot = std::clamp(std::abs(glm::dot(to_dquat(prev.orientation), to_dquat(cur.orientation))), 0.0, 1.0);
	const double angle = 2.0 * std::acos(dot);
	return angle > glm::radians(45.0);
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

	constexpr std::array depth_candidates{
	        vk::Format::eD32Sfloat,
	        vk::Format::eD24UnormS8Uint,
	        vk::Format::eX8D24UnormPack32,
	        vk::Format::eD32SfloatS8Uint,
	        vk::Format::eD16Unorm,
	};
	for (vk::Format fmt: depth_candidates)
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

	spdlog::info("Initialized XR_FB_space_warp: {}x{}, MV={} ({} images), Depth={} ({} images)",
	             mv_extent.width,
	             mv_extent.height,
	             vk::to_string(mv_format_),
	             mv_swapchain.images().size(),
	             vk::to_string(depth_format_),
	             depth_swapchain.images().size());

	// Combined single-pass RenderPass (Color = MV, Depth = Depth)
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

	vk::RenderPassCreateInfo rp_info{
	        .attachmentCount = static_cast<uint32_t>(attachments.size()),
	        .pAttachments = attachments.data(),
	        .subpassCount = 1,
	        .pSubpasses = &subpass,
	        .dependencyCount = static_cast<uint32_t>(dependencies.size()),
	        .pDependencies = dependencies.data(),
	};
	renderpass = vk::raii::RenderPass(device, rp_info);

	// Pipeline layout (128 B push constants, zero descriptors for Stage 1)
	vk::PushConstantRange pc_range{
	        .stageFlags = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
	        .offset = 0,
	        .size = sizeof(spacewarp_push_constants),
	};
	vk::PipelineLayoutCreateInfo layout_info{
	        .setLayoutCount = 0,
	        .pSetLayouts = nullptr,
	        .pushConstantRangeCount = 1,
	        .pPushConstantRanges = &pc_range,
	};
	pipeline_layout = vk::raii::PipelineLayout(device, layout_info);

	auto vertex_shader = load_shader(device, "spacewarp.vert");
	auto fragment_shader = load_shader(device, "spacewarp.frag");

	// Both pipelines share everything but the fragment shader and the layout
	auto make_pipeline = [&](vk::ShaderModule frag, vk::PipelineLayout layout) {
		vk::pipeline_builder pipeline_info{
		        .flags = {},
		        .Stages = {
		                {
		                        .stage = vk::ShaderStageFlagBits::eVertex,
		                        .module = *vertex_shader,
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
		                .cullMode = vk::CullModeFlagBits::eNone,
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

	pipeline_const = make_pipeline(*fragment_shader, *pipeline_layout);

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
		        vk::DescriptorSetLayoutBinding{
		                .binding = 0,
		                .descriptorType = vk::DescriptorType::eCombinedImageSampler,
		                .descriptorCount = 1,
		                .stageFlags = vk::ShaderStageFlagBits::eFragment,
		        },
		        vk::DescriptorSetLayoutBinding{
		                .binding = 1,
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
		                .pushConstantRangeCount = 1,
		                .pPushConstantRanges = &pc_range,
		        });

		auto depth_fragment_shader = load_shader(device, "spacewarp_depth.frag");
		pipeline_depth = make_pipeline(*depth_fragment_shader, *pipeline_layout_depth);
		depth_path_available_ = true;
		spdlog::info("XR_FB_space_warp real-depth pipeline ready (R16_UINT 2-layer, force_const_depth={})", live_force_const_depth_);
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

	// Pre-create per-eye 2D slice ImageViews for both swapchains
	const auto & mv_images = mv_swapchain.images();
	mv_image_views.reserve(mv_images.size() * view_count);
	for (vk::Image img: mv_images)
	{
		for (uint32_t view = 0; view < view_count; ++view)
		{
			mv_image_views.emplace_back(
			        device,
			        vk::ImageViewCreateInfo{
			                .image = img,
			                .viewType = vk::ImageViewType::e2D,
			                .format = mv_format_,
			                .subresourceRange = {
			                        .aspectMask = vk::ImageAspectFlagBits::eColor,
			                        .baseMipLevel = 0,
			                        .levelCount = 1,
			                        .baseArrayLayer = view,
			                        .layerCount = 1,
			                },
			        });
		}
	}

	const vk::ImageAspectFlags depth_aspect = depth_attachment_aspect(depth_format_);
	const auto & depth_images = depth_swapchain.images();
	depth_image_views.reserve(depth_images.size() * view_count);
	for (vk::Image img: depth_images)
	{
		for (uint32_t view = 0; view < view_count; ++view)
		{
			depth_image_views.emplace_back(
			        device,
			        vk::ImageViewCreateInfo{
			                .image = img,
			                .viewType = vk::ImageViewType::e2D,
			                .format = depth_format_,
			                .subresourceRange = {
			                        .aspectMask = depth_aspect,
			                        .baseMipLevel = 0,
			                        .levelCount = 1,
			                        .baseArrayLayer = view,
			                        .layerCount = 1,
			                },
			        });
		}
	}

	// Lazily populated (mv_idx, depth_idx, view) framebuffer cache
	framebuffers.reserve(mv_images.size() * depth_images.size() * view_count);
	for (size_t i = 0; i < mv_images.size() * depth_images.size() * view_count; ++i)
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
	    new_residual_scale != live_residual_scale_)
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
		spdlog::info("XR_FB_space_warp live config update: residual={}, residual_scale={:.2f}", new_residual, new_residual_scale);
		live_residual_ = new_residual;
		live_residual_scale_ = new_residual_scale;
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
	// Same decoded frame as an already uploaded slot (repeated video frame): reuse it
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

	// Previous contents are discarded; wait for any earlier fragment shader read
	cmd.pipelineBarrier(
	        vk::PipelineStageFlagBits::eFragmentShader,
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
	        vk::PipelineStageFlagBits::eFragmentShader,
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

vk::Framebuffer stream_spacewarp::get_framebuffer(int mv_idx, int depth_idx, uint32_t view)
{
	const size_t depth_count = depth_swapchain.images().size();
	const size_t fb_idx = (static_cast<size_t>(mv_idx) * depth_count + static_cast<size_t>(depth_idx)) * view_count + view;
	auto & fb = framebuffers[fb_idx];
	if (not *fb)
	{
		std::array attachments{
		        *mv_image_views[static_cast<size_t>(mv_idx) * view_count + view],
		        *depth_image_views[static_cast<size_t>(depth_idx) * view_count + view],
		};
		vk::FramebufferCreateInfo fb_info{
		        .renderPass = *renderpass,
		        .attachmentCount = static_cast<uint32_t>(attachments.size()),
		        .pAttachments = attachments.data(),
		        .width = static_cast<uint32_t>(mv_extent.width),
		        .height = static_cast<uint32_t>(mv_extent.height),
		        .layers = 1,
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

	// Effective depth source: real depth needs the pipeline and a complete decoded frame,
	// otherwise fall back to Stage 1 constant depth (and skip synthesis for this frame)
	const wivrn::decoded_depth_frame * real_depth = nullptr;
	if (input.depth.mode != depth_encoding::constant_meters and depth_path_available_ and input.depth.frame)
	{
		const auto & f = *input.depth.frame;
		if (f.valid and f.width > 0 and f.height > 0 and
		    f.pixels.size() == size_t(f.width) * f.height * view_count)
			real_depth = &f;
	}

	// Lazy image/staging allocation + CPU copy, before anything is recorded into cmd.
	// An allocation failure permanently disables real depth instead of failing every frame.
	depth_upload_slot * depth_slot = nullptr;
	if (real_depth)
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
		}
	}

	const depth_encoding depth_mode = real_depth ? input.depth.mode : depth_encoding::constant_meters;
	const bool depth_fallback = input.depth.mode != depth_encoding::constant_meters and not real_depth;

	// Sanitize depth bounds for the OpenXR Standard-Z depth swapchain (0 < out_near_z < out_far_z).
	// Keep enc_near_z = real_depth->near_z[view] untouched (e.g. 0.001 m for VRChat) so
	// spacewarp_depth.frag.glsl decodes exact meters before clamping to [out_near_z, out_far_z].
	std::array<float, view_count> cur_near_z{};
	std::array<float, view_count> cur_far_z{};
	const float min_out_near = (depth_format_ == vk::Format::eD16Unorm) ? 0.05f : 0.02f;
	const float default_near = std::clamp(live_near_z_, min_out_near, 10.0f);
	const float default_far = std::max(live_far_z_, default_near * 2.0f);
	const float const_depth_m = live_const_depth_m_;

	for (uint32_t v = 0; v < view_count; ++v)
	{
		float zn = (depth_mode == depth_encoding::constant_meters) ? default_near : input.depth.near_z[v];
		float zf = (depth_mode == depth_encoding::constant_meters) ? default_far : input.depth.far_z[v];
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

	// Validate poses & FOVs (Trigger #8)
	const bool poses_valid =
	        input.eye_frames_match and
	        is_pose_valid(input.pose[0]) and is_pose_valid(input.pose[1]) and
	        is_fov_valid(input.fov[0]) and is_fov_valid(input.fov[1]) and
	        is_pose_valid(input.app_space_delta_pose);

	bool frame_skip = false;
	bool update_history = false;

	if (not poses_valid)
	{
		frame_skip = true;
		history.valid = false; // Never poison history with invalid data
	}
	else if (input.repeated_frame or (history.valid and input.frame_index == history.frame_index))
	{
		// Trigger #3: duplicate video frame -> skip synthesis, preserve last unique history
		frame_skip = true;
		update_history = false;
	}
	else
	{
		update_history = true;

		if (not history.valid or                                     // Trigger #1 / #2
		    input.external_discontinuity or                          // Trigger #5 / #9
		    input.depth.discontinuity or                             // Trigger #10
		    depth_fallback or                                        // Real depth requested but unusable
		    live_force_skip_ or                                      // Trigger #11
		    depth_mode != history.depth_mode or                      // Depth source switch
		    input.cropped != history.cropped or                      // Trigger #9
		    input.use_alpha != history.use_alpha or                  // Trigger #9
		    std::abs(input.height_offset - history.height_offset) > 1e-4f) // Trigger #6
		{
			frame_skip = true;
		}
		else
		{
			// Trigger #4: server dropped frame / non-monotonic index / display-time jump
			if (input.frame_index <= history.frame_index or input.frame_index - history.frame_index > 1)
				frame_skip = true;

			if (not frame_skip and input.predicted_display_period > 0 and history.display_time > 0)
			{
				const XrDuration max_dt = input.predicted_display_period * std::max<uint32_t>(1, input.fps_divider) * 5 / 2;
				const XrDuration dt = input.predicted_display_time - history.display_time;
				if (dt <= 0 or dt > max_dt)
					frame_skip = true;
			}

			// Trigger #7: large pose jump / teleport / tracking discontinuity
			if (not frame_skip and
			    (pose_jump_exceeded(history.pose[0], input.pose[0]) or
			     pose_jump_exceeded(history.pose[1], input.pose[1])))
			{
				frame_skip = true;
			}
		}
	}

	// Stage 4b.2 residual motion: only on top of real depth, and only if it describes the motion
	// from the frame in history (the server computes it against the previous frame it processed)
	const wivrn::decoded_flow_frame * flow = nullptr;
	if (not depth_slot or frame_skip or not flow_dummy.image)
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

	const glm::vec3 mv_scale = compute_mv_scale(live_mv_flip_);
	const bool identity_delta = is_identity_pose(input.app_space_delta_pose);
	const glm::dmat4 delta_mat = identity_delta ? glm::dmat4(1.0) : pose_to_dmat4(input.app_space_delta_pose);

	// Resolve all per-eye framebuffers before recording any commands into `cmd`,
	// so a lazy Framebuffer allocation failure never leaves a partially recorded
	// render pass referencing swapchain images released on exception rollback.
	std::array<vk::Framebuffer, view_count> fbs{};
	for (uint32_t view = 0; view < view_count; ++view)
		fbs[view] = get_framebuffer(acquired.mv_index(), acquired.depth_index(), view);

	// Real-depth staging -> image copy + barriers: transfers are not allowed inside a render pass
	if (depth_slot)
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

	const vk::PipelineLayout layout = depth_slot ? *pipeline_layout_depth : *pipeline_layout;
	const vk::Pipeline pipeline = depth_slot ? *pipeline_depth : *pipeline_const;
	const vk::DescriptorImageInfo depth_image_info{
	        .sampler = *depth_rx_sampler,
	        .imageView = depth_slot ? *depth_slot->view : vk::ImageView{},
	        .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
	};
	const vk::DescriptorImageInfo flow_image_info{
	        .sampler = *flow_sampler,
	        .imageView = flow_slot ? *flow_slot->view : (*flow_dummy.view ? *flow_dummy.view : vk::ImageView{}),
	        .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
	};
	// SNORM 1.0 = 127 quantization units
	const uint32_t residual_scale =
	        flow ? glm::packHalf2x16(glm::vec2(flow->ndc_step[0], flow->ndc_step[1]) * (127.0f * live_residual_scale_)) : 0u;
	const uint32_t luma_size = flow ? uint32_t(flow->luma_width) | (uint32_t(flow->luma_height) << 16) : 0u;

	std::array<XrCompositionLayerSpaceWarpInfoFB, view_count> infos{};

	for (uint32_t view = 0; view < view_count; ++view)
	{
		const float zn = cur_near_z[view];
		const float zf = cur_far_z[view];

		glm::mat4 prev_clip_from_cur_view(1.0f);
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
				prev_view_from_cur_view =
				        pose_to_view_dmat4(history.pose[view]) * delta_mat * pose_to_dmat4(input.pose[view]);
			}

			const glm::dmat4 prev_proj = spacewarp_projection_matrix(
			        history.fov[view],
			        static_cast<double>(history.near_z[view]),
			        static_cast<double>(history.far_z[view]));
			prev_clip_from_cur_view = glm::mat4(prev_proj * prev_view_from_cur_view);
		}

		// Compute clamped const_ndc_z for Stage 1 fixed-function depth write;
		// Stage 2 (depth_mode != constant_meters) sets pc.mv_scale.w = 0.0f so spacewarp.vert
		// never depth-clips the fullscreen triangle before spacewarp_depth.frag writes gl_FragDepth.
		const float clamped_const_d = std::clamp(const_depth_m, zn, zf);
		const float const_ndc_z =
		        (depth_mode == depth_encoding::constant_meters)
		                ? std::clamp((zf * (clamped_const_d - zn)) / (clamped_const_d * (zf - zn)), 0.0f, 1.0f)
		                : 0.0f;

		const glm::vec4 cur_tan_lr_tb = poses_valid
		                                        ? glm::vec4(
		                                                  std::tan(input.fov[view].angleLeft),
		                                                  std::tan(input.fov[view].angleRight),
		                                                  std::tan(input.fov[view].angleUp),
		                                                  std::tan(input.fov[view].angleDown))
		                                        : glm::vec4(-1.0f, 1.0f, 1.0f, -1.0f);

		// Constant depth: (near, far, const_d, log2(far / near))
		// Real depth:     (out_near, out_far, enc_near, enc_far), see spacewarp_depth.frag.glsl
		const glm::vec4 depth_params =
		        depth_slot
		                // Scaling both encoding planes scales every decoded depth linearly
		                ? glm::vec4(zn, zf, real_depth->near_z[view] * live_depth_scale_, real_depth->far_z[view] * live_depth_scale_)
		                : glm::vec4(zn, zf, clamped_const_d, std::log2(zf / zn));

		const spacewarp_push_constants pc{
		        .prev_clip_from_cur_view = prev_clip_from_cur_view,
		        .cur_tan_lr_tb = cur_tan_lr_tb,
		        .depth_params = depth_params,
		        .mv_scale = glm::vec4(mv_scale, const_ndc_z),
		        .packed = view | (static_cast<uint32_t>(depth_mode) << 8) | ((frame_skip ? 1u : 0u) << 16),
		        .min_depth_bits = std::bit_cast<uint32_t>(live_min_depth_m_),
		        .residual_scale = residual_scale,
		        .luma_size = luma_size,
		};

		vk::RenderPassBeginInfo rp_begin{
		        .renderPass = *renderpass,
		        .framebuffer = fbs[view],
		        .renderArea = {
		                .offset = {0, 0},
		                .extent = {
		                        .width = static_cast<uint32_t>(mv_extent.width),
		                        .height = static_cast<uint32_t>(mv_extent.height),
		                },
		        },
		};

		cmd.beginRenderPass(rp_begin, vk::SubpassContents::eInline);
		cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline);
		if (depth_slot)
		{
			cmd.pushDescriptorSetKHR(
			        vk::PipelineBindPoint::eGraphics,
			        layout,
			        0,
			        std::array{
			                vk::WriteDescriptorSet{
			                        .dstBinding = 0,
			                        .dstArrayElement = 0,
			                        .descriptorCount = 1,
			                        .descriptorType = vk::DescriptorType::eCombinedImageSampler,
			                        .pImageInfo = &depth_image_info,
			                },
			                vk::WriteDescriptorSet{
			                        .dstBinding = 1,
			                        .dstArrayElement = 0,
			                        .descriptorCount = 1,
			                        .descriptorType = vk::DescriptorType::eCombinedImageSampler,
			                        .pImageInfo = &flow_image_info,
			                },
			        });
		}
		cmd.pushConstants<spacewarp_push_constants>(
		        layout,
		        vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
		        0,
		        pc);
		cmd.draw(3, 1, 0, 0);
		cmd.endRenderPass();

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
		        .appSpaceDeltaPose = input.app_space_delta_pose,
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
		        .nearZ = zn,
		        .farZ = zf,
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
		history.depth_mode = depth_mode;
		history.pose = input.pose;
		history.fov = input.fov;
		history.near_z = cur_near_z;
		history.far_z = cur_far_z;
	}

	return infos;
}
