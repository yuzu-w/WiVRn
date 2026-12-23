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

#include "depth_capture.h"

#include "os/os_time.h"
#include "util/u_logging.h"
#include "util/u_time.h"
#include "utils/wivrn_vk_bundle.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <format>
#include <pthread.h>
#include <string_view>

namespace
{

struct push_constants_t
{
	int32_t src_rect[2][4];
	float depth_range[2][4];
	float log_params[2][4];
	uint32_t dims[4];
};
static_assert(sizeof(push_constants_t) == 112);

uint32_t div_up(uint32_t a, uint32_t b)
{
	return (a + b - 1u) / b;
}

uint16_t sanitize_dim(uint16_t dim)
{
	uint16_t clamped = std::clamp<uint16_t>(dim, 64, wivrn::spacewarp_max_depth_dim);
	// Shader packs 2 horizontal pixels per uint32_t, so width must be even.
	return static_cast<uint16_t>(clamped & ~1u);
}

vk::raii::Sampler make_sampler(wivrn::vk_bundle & vk)
{
	vk::raii::Sampler res{
	        vk.device,
	        vk::SamplerCreateInfo{
	                .magFilter = vk::Filter::eNearest,
	                .minFilter = vk::Filter::eNearest,
	                .mipmapMode = vk::SamplerMipmapMode::eNearest,
	                .addressModeU = vk::SamplerAddressMode::eClampToEdge,
	                .addressModeV = vk::SamplerAddressMode::eClampToEdge,
	                .addressModeW = vk::SamplerAddressMode::eClampToEdge,
	        },
	};
	vk.name(*res, "depth_capture sampler");
	return res;
}

vk::raii::DescriptorSetLayout make_ds_layout(wivrn::vk_bundle & vk)
{
	std::array bindings{
	        vk::DescriptorSetLayoutBinding{
	                .binding = 0,
	                .descriptorType = vk::DescriptorType::eCombinedImageSampler,
	                .descriptorCount = 2,
	                .stageFlags = vk::ShaderStageFlagBits::eCompute,
	        },
	        vk::DescriptorSetLayoutBinding{
	                .binding = 1,
	                .descriptorType = vk::DescriptorType::eStorageBuffer,
	                .descriptorCount = 1,
	                .stageFlags = vk::ShaderStageFlagBits::eCompute,
	        },
	};
	vk::raii::DescriptorSetLayout res{
	        vk.device,
	        vk::DescriptorSetLayoutCreateInfo{
	                .bindingCount = static_cast<uint32_t>(bindings.size()),
	                .pBindings = bindings.data(),
	        },
	};
	vk.name(*res, "depth_capture ds layout");
	return res;
}

vk::raii::PipelineLayout make_pipeline_layout(wivrn::vk_bundle & vk, vk::DescriptorSetLayout ds_layout)
{
	vk::PushConstantRange range{
	        .stageFlags = vk::ShaderStageFlagBits::eCompute,
	        .offset = 0,
	        .size = sizeof(push_constants_t),
	};
	vk::raii::PipelineLayout res{
	        vk.device,
	        vk::PipelineLayoutCreateInfo{
	                .setLayoutCount = 1,
	                .pSetLayouts = &ds_layout,
	                .pushConstantRangeCount = 1,
	                .pPushConstantRanges = &range,
	        },
	};
	vk.name(*res, "depth_capture pipeline layout");
	return res;
}

vk::raii::Pipeline make_pipeline(wivrn::vk_bundle & vk, vk::PipelineLayout layout)
{
	auto shader = vk.load_shader("depth_downsample");
	vk::raii::Pipeline res{
	        vk.device,
	        nullptr,
	        vk::ComputePipelineCreateInfo{
	                .stage = {
	                        .stage = vk::ShaderStageFlagBits::eCompute,
	                        .module = *shader,
	                        .pName = "main",
	                },
	                .layout = layout,
	        },
	};
	vk.name(*res, "depth_capture pipeline");
	return res;
}

vk::raii::DescriptorPool make_ds_pool(wivrn::vk_bundle & vk)
{
	std::array pool_sizes{
	        vk::DescriptorPoolSize{
	                .type = vk::DescriptorType::eCombinedImageSampler,
	                .descriptorCount = static_cast<uint32_t>(2 * wivrn::depth_capture::num_slots),
	        },
	        vk::DescriptorPoolSize{
	                .type = vk::DescriptorType::eStorageBuffer,
	                .descriptorCount = static_cast<uint32_t>(wivrn::depth_capture::num_slots),
	        },
	};
	vk::raii::DescriptorPool res{
	        vk.device,
	        vk::DescriptorPoolCreateInfo{
	                .maxSets = static_cast<uint32_t>(wivrn::depth_capture::num_slots),
	                .poolSizeCount = static_cast<uint32_t>(pool_sizes.size()),
	                .pPoolSizes = pool_sizes.data(),
	        },
	};
	vk.name(*res, "depth_capture ds pool");
	return res;
}

vk::raii::Semaphore make_timeline_semaphore(wivrn::vk_bundle & vk, const char * debug_name)
{
	vk::raii::Semaphore res{
	        vk.device,
	        vk::StructureChain{
	                vk::SemaphoreCreateInfo{},
	                vk::SemaphoreTypeCreateInfo{
	                        .semaphoreType = vk::SemaphoreType::eTimeline,
	                        .initialValue = 0,
	                },
	        }
	                .get(),
	};
	vk.name(*res, debug_name);
	return res;
}

} // namespace

namespace wivrn
{

depth_capture::depth_capture(vk_bundle & vk, uint16_t width, uint16_t height, depth_sink_fn sink) :
        vk(vk),
        target_width(sanitize_dim(width)),
        target_height(sanitize_dim(height)),
        sampler(make_sampler(vk)),
        ds_layout(make_ds_layout(vk)),
        pipeline_layout(make_pipeline_layout(vk, *ds_layout)),
        pipeline(make_pipeline(vk, *pipeline_layout)),
        ds_pool(make_ds_pool(vk)),
        compute_sem(make_timeline_semaphore(vk, "depth_capture compute_sem")),
        copy_sem(make_timeline_semaphore(vk, "depth_capture copy_sem")),
        sink_(std::move(sink))
{
	if (const char * env = std::getenv("WIVRN_SPACEWARP_DEPTH_FILTER"); env and std::string_view(env) == "nearest")
		nearest_only_ = true;

	if (const char * env = std::getenv("WIVRN_SPACEWARP_DEPTH_PRECISION"); env and *env)
	{
		int val = std::atoi(env);
		if (val >= spacewarp_min_precision_bits and val <= spacewarp_max_precision_bits)
			precision_bits_ = static_cast<uint8_t>(val);
	}

	if (const char * env = std::getenv("WIVRN_SPACEWARP_DEPTH_FORMAT"); env and std::string_view(env) == "standard")
		depth_format_ = spacewarp_depth_format::d16_unorm_standard;

	if (const char * env = std::getenv("WIVRN_SPACEWARP_DEPTH_COMPRESSION"); env)
	{
		std::string_view sv(env);
		if (sv == "none")
			compression_ = spacewarp_compression::none;
		else if (sv == "zlib")
			compression_ = spacewarp_compression::zlib_med_bs;
		else if (sv == "lz4" and spacewarp_compression_supported(spacewarp_compression::lz4_med_bs))
			compression_ = spacewarp_compression::lz4_med_bs;
	}

	const vk::DeviceSize buf_bytes = static_cast<vk::DeviceSize>(target_width) * target_height * 2u * sizeof(uint16_t);
	std::array<vk::DescriptorSetLayout, num_slots> layouts;
	layouts.fill(*ds_layout);
	auto allocated_sets = vk.device.allocateDescriptorSets(vk::DescriptorSetAllocateInfo{
	        .descriptorPool = *ds_pool,
	        .descriptorSetCount = static_cast<uint32_t>(layouts.size()),
	        .pSetLayouts = layouts.data(),
	});

	for (size_t i = 0; i < num_slots; ++i)
	{
		auto & slot = slots[i];
		slot.cmd_pool = vk::raii::CommandPool{
		        vk.device,
		        vk::CommandPoolCreateInfo{
		                .flags = vk::CommandPoolCreateFlagBits::eTransient,
		                .queueFamilyIndex = vk.queue.family_index,
		        },
		};
		slot.cmd = std::move(vk.device.allocateCommandBuffers(vk::CommandBufferAllocateInfo{
		        .commandPool = *slot.cmd_pool,
		        .level = vk::CommandBufferLevel::ePrimary,
		        .commandBufferCount = 1,
		})[0]);
		slot.ds = allocated_sets[i].release();
		slot.gpu_out = buffer_allocation{
		        vk.device,
		        vk::BufferCreateInfo{
		                .size = buf_bytes,
		                .usage = vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferSrc,
		        },
		        VmaAllocationCreateInfo{
		                .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
		        },
		        std::format("depth_capture gpu_out {}", i),
		};
		slot.staging_buf = buffer_allocation{
		        vk.device,
		        vk::BufferCreateInfo{
		                .size = buf_bytes,
		                .usage = vk::BufferUsageFlagBits::eTransferDst,
		        },
		        VmaAllocationCreateInfo{
		                .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
		                .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
		        },
		        std::format("depth_capture staging {}", i),
		};

		vk::DescriptorBufferInfo out_info{
		        .buffer = slot.gpu_out,
		        .offset = 0,
		        .range = buf_bytes,
		};
		vk.device.updateDescriptorSets(
		        vk::WriteDescriptorSet{
		                .dstSet = slot.ds,
		                .dstBinding = 1,
		                .descriptorCount = 1,
		                .descriptorType = vk::DescriptorType::eStorageBuffer,
		                .pBufferInfo = &out_info,
		        },
		        {});
	}

	U_LOG_I("SpaceWarp depth_capture initialized: %ux%u per eye, %u-bit, format=%u, compression=%u, filter=%s",
	        target_width,
	        target_height,
	        precision_bits_,
	        static_cast<unsigned>(depth_format_),
	        static_cast<unsigned>(compression_),
	        nearest_only_ ? "nearest" : "min-depth");

	sender_thread = std::jthread([this](std::stop_token stop) { sender_loop(stop); });
}

depth_capture::~depth_capture()
{
	sender_thread.request_stop();
	queue_cv.notify_all();
	if (sender_thread.joinable())
		sender_thread.join();

	if (sem_seq > 0)
	{
		try
		{
			std::array sems{*compute_sem, *copy_sem};
			std::array vals{sem_seq, sem_seq};
			(void)vk.device.waitSemaphores(
			        vk::SemaphoreWaitInfo{
			                .semaphoreCount = static_cast<uint32_t>(sems.size()),
			                .pSemaphores = sems.data(),
			                .pValues = vals.data(),
			        },
			        U_TIME_1S_IN_NS);
		}
		catch (...)
		{
		}
	}
}

void depth_capture::set_sink(depth_sink_fn sink)
{
	std::lock_guard lock(sink_mutex);
	sink_ = std::move(sink);
}

std::optional<size_t> depth_capture::try_acquire_slot()
{
	for (size_t attempt = 0; attempt < num_slots; ++attempt)
	{
		const size_t idx = (next_slot + attempt) % num_slots;
		uint8_t expected = 0;
		if (slots[idx].busy.compare_exchange_strong(expected, 1, std::memory_order_acq_rel))
		{
			next_slot = (idx + 1) % num_slots;
			return idx;
		}
	}
	return std::nullopt;
}

void depth_capture::enqueue_slot(size_t slot_idx)
{
	{
		std::lock_guard lock(queue_mutex);
		pending_slots.push_back(slot_idx);
	}
	queue_cv.notify_one();
}

std::optional<uint64_t> depth_capture::submit_native_depth(const native_depth_input & input)
{
	if (not input.depth_views[0] or not input.depth_views[1])
		return std::nullopt;

	const auto clips = normalize_spacewarp_clip_planes(input.near_z, input.far_z, input.min_depth, input.max_depth);
	if (not clips.valid)
	{
		submit_discontinuity(input.frame_idx, 0);
		return std::nullopt;
	}

	auto maybe_idx = try_acquire_slot();
	if (not maybe_idx)
		return std::nullopt;

	const size_t idx = *maybe_idx;
	auto & slot = slots[idx];

	try
	{
		push_constants_t pc{};
		std::array<bool, 2> flip_x{};
		std::array<bool, 2> flip_y{input.flip_y, input.flip_y};
		for (size_t eye = 0; eye < 2; ++eye)
		{
			int32_t x = input.rects[eye].offset.w;
			int32_t y = input.rects[eye].offset.h;
			int32_t w = input.rects[eye].extent.w;
			int32_t h = input.rects[eye].extent.h;
			if (w < 0)
			{
				flip_x[eye] = true;
				x += w;
				w = -w;
			}
			if (h < 0)
			{
				flip_y[eye] = not flip_y[eye];
				y += h;
				h = -h;
			}
			if (w <= 0 or h <= 0)
			{
				slot.busy.store(0, std::memory_order_release);
				submit_discontinuity(input.frame_idx, 0);
				return std::nullopt;
			}

			pc.src_rect[eye][0] = x;
			pc.src_rect[eye][1] = y;
			pc.src_rect[eye][2] = w;
			pc.src_rect[eye][3] = h;

			pc.depth_range[eye][0] = clips.min_depth[eye];
			pc.depth_range[eye][1] = clips.inv_depth_span[eye];
			pc.depth_range[eye][2] = clips.inv_z0[eye];
			pc.depth_range[eye][3] = clips.inv_z1[eye];

			pc.log_params[eye][0] = clips.near_z[eye];
			pc.log_params[eye][1] = 1.0f / std::log2(clips.far_z[eye] / clips.near_z[eye]);
			pc.log_params[eye][2] = clips.far_z[eye];
			pc.log_params[eye][3] = 0.0f;
		}

		uint32_t shader_flags = 0;
		if (flip_y[0])
			shader_flags |= (1u << 0);
		if (clips.reversed_z[0])
			shader_flags |= (1u << 1);
		if (clips.reversed_z[1])
			shader_flags |= (1u << 2);
		if (nearest_only_)
			shader_flags |= (1u << 3);
		if (depth_format_ == spacewarp_depth_format::d16_unorm_standard)
			shader_flags |= (1u << 4);
		if (flip_y[1])
			shader_flags |= (1u << 5);
		if (flip_x[0])
			shader_flags |= (1u << 6);
		if (flip_x[1])
			shader_flags |= (1u << 7);

		pc.dims[0] = target_width;
		pc.dims[1] = target_height;
		pc.dims[2] = (1u << precision_bits_) - 1u;
		pc.dims[3] = shader_flags;

		std::array src_infos{
		        vk::DescriptorImageInfo{
		                .sampler = *sampler,
		                .imageView = input.depth_views[0],
		                .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
		        },
		        vk::DescriptorImageInfo{
		                .sampler = *sampler,
		                .imageView = input.depth_views[1],
		                .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
		        },
		};
		vk.device.updateDescriptorSets(
		        vk::WriteDescriptorSet{
		                .dstSet = slot.ds,
		                .dstBinding = 0,
		                .descriptorCount = static_cast<uint32_t>(src_infos.size()),
		                .descriptorType = vk::DescriptorType::eCombinedImageSampler,
		                .pImageInfo = src_infos.data(),
		        },
		        {});

		const vk::DeviceSize copy_bytes = static_cast<vk::DeviceSize>(target_width) * target_height * 2u * sizeof(uint16_t);

		slot.cmd_pool.reset();
		slot.cmd.begin(vk::CommandBufferBeginInfo{.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
		slot.cmd.bindPipeline(vk::PipelineBindPoint::eCompute, *pipeline);
		slot.cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *pipeline_layout, 0, slot.ds, {});
		slot.cmd.pushConstants<push_constants_t>(*pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0, pc);
		slot.cmd.dispatch(div_up(target_width / 2u, 8u), div_up(target_height, 8u), 2u);

		vk::BufferMemoryBarrier2 compute_to_copy{
		        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
		        .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
		        .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
		        .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
		        .buffer = slot.gpu_out,
		        .offset = 0,
		        .size = copy_bytes,
		};
		slot.cmd.pipelineBarrier2(vk::DependencyInfo{
		        .bufferMemoryBarrierCount = 1,
		        .pBufferMemoryBarriers = &compute_to_copy,
		});

		slot.cmd.copyBuffer(slot.gpu_out, slot.staging_buf, vk::BufferCopy{.srcOffset = 0, .dstOffset = 0, .size = copy_bytes});

		vk::BufferMemoryBarrier2 copy_to_host{
		        .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
		        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
		        .dstStageMask = vk::PipelineStageFlagBits2::eHost,
		        .dstAccessMask = vk::AccessFlagBits2::eHostRead,
		        .buffer = slot.staging_buf,
		        .offset = 0,
		        .size = copy_bytes,
		};
		slot.cmd.pipelineBarrier2(vk::DependencyInfo{
		        .bufferMemoryBarrierCount = 1,
		        .pBufferMemoryBarriers = &copy_to_host,
		});
		slot.cmd.end();

		const uint64_t seq = sem_seq + 1;
		slot.copy_sem_value = seq;
		slot.frame_idx = input.frame_idx;
		slot.width = target_width;
		slot.height = target_height;
		slot.near_z = clips.near_z;
		slot.far_z = clips.far_z;
		slot.format = depth_format_;
		slot.precision_bits = precision_bits_;
		slot.flags = 0;
		if (clips.infinite_far)
			slot.flags |= spacewarp_flag_infinite_far;
		if (input.discontinuity)
			slot.flags |= spacewarp_flag_discontinuity;
		slot.app_delta.reset();
		slot.hands = input.hands;
		slot.overlays = input.overlays;
		slot.has_residual_mv = false;
		slot.mv_pixels.clear();
		slot.mode = slot_mode::gpu_readback;

		vk::CommandBufferSubmitInfo cmd_info{.commandBuffer = *slot.cmd};
		std::array signal_infos{
		        vk::SemaphoreSubmitInfo{
		                .semaphore = *compute_sem,
		                .value = seq,
		                .stageMask = vk::PipelineStageFlagBits2::eComputeShader,
		        },
		        vk::SemaphoreSubmitInfo{
		                .semaphore = *copy_sem,
		                .value = seq,
		                .stageMask = vk::PipelineStageFlagBits2::eCopy,
		        },
		};
		{
			std::unique_lock lock{vk.queue.mutex};
			vk.queue.queue.submit2(vk::SubmitInfo2{
			        .commandBufferInfoCount = 1,
			        .pCommandBufferInfos = &cmd_info,
			        .signalSemaphoreInfoCount = static_cast<uint32_t>(signal_infos.size()),
			        .pSignalSemaphoreInfos = signal_infos.data(),
			});
		}
		sem_seq = seq;

		enqueue_slot(idx);
		return seq;
	}
	catch (const std::exception & e)
	{
		U_LOG_W("depth_capture::submit_native_depth failed: %s", e.what());
		slot.busy.store(0, std::memory_order_release);
		return std::nullopt;
	}
}

bool depth_capture::submit_cpu_depth(
        uint64_t frame_idx,
        uint16_t width,
        uint16_t height,
        const std::array<float, 2> & near_z,
        const std::array<float, 2> & far_z,
        spacewarp_depth_format format,
        uint8_t precision_bits,
        uint8_t flags,
        std::span<const uint16_t> planar_stereo,
        std::optional<to_headset::spacewarp_data_shard::app_delta_t> app_delta,
        const std::array<std::optional<XrPosef>, 2> & hands,
        std::span<const to_headset::spacewarp_data_shard::overlay_t> overlays,
        const residual_mv_cpu_input * residual_mv)
{
	if (width < spacewarp_min_depth_dim or width > spacewarp_max_depth_dim or
	    height < spacewarp_min_depth_dim or height > spacewarp_max_depth_dim or
	    precision_bits < spacewarp_min_precision_bits or precision_bits > spacewarp_max_precision_bits)
		return false;

	const size_t expected_pixels = static_cast<size_t>(width) * height * 2u;
	if (planar_stereo.size() != expected_pixels)
		return false;

	for (size_t v = 0; v < 2; ++v)
	{
		if (not std::isfinite(near_z[v]) or not std::isfinite(far_z[v]) or
		    near_z[v] <= 0.0f or far_z[v] <= near_z[v])
			return false;
	}

	auto maybe_idx = try_acquire_slot();
	if (not maybe_idx)
		return false;

	const size_t idx = *maybe_idx;
	auto & slot = slots[idx];
	slot.frame_idx = frame_idx;
	slot.width = width;
	slot.height = height;
	slot.near_z = near_z;
	slot.far_z = far_z;
	slot.format = format;
	slot.precision_bits = precision_bits;
	slot.flags = static_cast<uint8_t>(flags & ~spacewarp_flag_has_mv);
	slot.app_delta = app_delta;
	slot.hands = hands;
	slot.overlays.assign(overlays.begin(), overlays.end());
	slot.mode = slot_mode::cpu_pixels;
	slot.cpu_pixels.assign(planar_stereo.begin(), planar_stereo.end());

	slot.has_residual_mv = false;
	slot.mv_pixels.clear();
	if (residual_mv and not residual_mv->pixels.empty() and
	    std::isfinite(residual_mv->max_abs_ndc) and residual_mv->max_abs_ndc > 0.0f)
	{
		size_t expected_mv_samples = 0;
		if (spacewarp_validate_mv_bboxes(residual_mv->bbox, residual_mv->width, residual_mv->height, expected_mv_samples) and
		    expected_mv_samples == residual_mv->pixels.size())
		{
			slot.has_residual_mv = true;
			slot.mv_width = residual_mv->width;
			slot.mv_height = residual_mv->height;
			slot.mv_bbox = residual_mv->bbox;
			slot.mv_max_abs_ndc = residual_mv->max_abs_ndc;
			slot.mv_pixels.assign(residual_mv->pixels.begin(), residual_mv->pixels.end());
		}
	}

	enqueue_slot(idx);
	return true;
}

void depth_capture::submit_discontinuity(uint64_t frame_idx, uint8_t extra_flags)
{
	auto maybe_idx = try_acquire_slot();
	if (not maybe_idx)
		return;

	const size_t idx = *maybe_idx;
	auto & slot = slots[idx];
	slot.frame_idx = frame_idx;
	slot.width = 0;
	slot.height = 0;
	slot.near_z = {0.05f, 0.05f};
	slot.far_z = {1000.0f, 1000.0f};
	slot.format = depth_format_;
	slot.precision_bits = precision_bits_;
	slot.flags = static_cast<uint8_t>(spacewarp_flag_discontinuity | (extra_flags & ~spacewarp_mv_flags));
	slot.app_delta.reset();
	slot.hands = {};
	slot.overlays.clear();
	slot.has_residual_mv = false;
	slot.mv_pixels.clear();
	slot.mode = slot_mode::discontinuity_only;

	enqueue_slot(idx);
}

void depth_capture::sender_loop(std::stop_token stop)
{
	pthread_setname_np(pthread_self(), "depth_sender");

	spacewarp_codec_context codec_ctx;
	std::vector<uint8_t> compressed;
	std::vector<uint8_t> mv_compressed;

	while (not stop.stop_requested())
	{
		size_t idx = 0;
		{
			std::unique_lock lock(queue_mutex);
			queue_cv.wait(lock, [&]() { return stop.stop_requested() or not pending_slots.empty(); });
			if (stop.stop_requested())
				break;
			idx = pending_slots.front();
			pending_slots.pop_front();
		}

		auto & slot = slots[idx];
		struct slot_releaser
		{
			std::atomic<uint8_t> & busy;
			~slot_releaser()
			{
				busy.store(0, std::memory_order_release);
			}
		} releaser{slot.busy};

		depth_sink_fn sink_copy;
		{
			std::lock_guard lock(sink_mutex);
			sink_copy = sink_;
		}

		if (slot.mode == slot_mode::gpu_readback)
		{
			const uint64_t wait_val = slot.copy_sem_value;
			const vk::Semaphore wait_sem = *copy_sem;
			const auto res = vk.device.waitSemaphores(
			        vk::SemaphoreWaitInfo{
			                .semaphoreCount = 1,
			                .pSemaphores = &wait_sem,
			                .pValues = &wait_val,
			        },
			        U_TIME_1S_IN_NS);
			if (res != vk::Result::eSuccess)
			{
				U_LOG_W("depth_capture: copy_sem wait timed out for frame %lu", static_cast<unsigned long>(slot.frame_idx));
				continue;
			}
		}

		if (not sink_copy)
			continue;

		if (slot.mode == slot_mode::discontinuity_only)
		{
			encoded_depth_frame out{
			        .frame_idx = slot.frame_idx,
			        .width = 0,
			        .height = 0,
			        .near_z = slot.near_z,
			        .far_z = slot.far_z,
			        .uncompressed_size = 0,
			        .depth_format = slot.format,
			        .compression = spacewarp_compression::none,
			        .precision_bits = slot.precision_bits,
			        .flags = static_cast<uint8_t>(slot.flags | spacewarp_flag_discontinuity),
			        .compressed_payload = {},
			};
			try
			{
				sink_copy(out);
			}
			catch (const std::exception & e)
			{
				U_LOG_W("depth_capture sink error: %s", e.what());
			}
			continue;
		}

		std::span<const uint16_t> pixels;
		const size_t pixel_count = static_cast<size_t>(slot.width) * slot.height * 2u;
		if (slot.mode == slot_mode::gpu_readback)
		{
			const vk::DeviceSize byte_size = pixel_count * sizeof(uint16_t);
			vmaInvalidateAllocation(vk_allocator::instance(), slot.staging_buf, 0, byte_size);
			pixels = {slot.staging_buf.data<const uint16_t>(), pixel_count};
		}
		else
		{
			pixels = slot.cpu_pixels;
		}

		uint32_t uncompressed_size = 0;
		if (not spacewarp_encode_depth(
		            codec_ctx,
		            pixels,
		            slot.width,
		            slot.height,
		            slot.precision_bits,
		            compression_,
		            compressed,
		            uncompressed_size))
		{
			U_LOG_W("depth_capture: encode failed for frame %lu", static_cast<unsigned long>(slot.frame_idx));
			continue;
		}

		// Keep mode and presence together, including when compression or the byte budget drops MV.
		uint8_t out_flags = static_cast<uint8_t>(slot.flags & ~spacewarp_mv_flags);
		std::optional<to_headset::spacewarp_data_shard::residual_mv_t> out_mv;
		if (slot.has_residual_mv and not slot.mv_pixels.empty())
		{
			uint32_t mv_uncompressed_size = 0;
			if (spacewarp_encode_residual_mv(
			            codec_ctx,
			            slot.mv_pixels,
			            compression_,
			            mv_compressed,
			            mv_uncompressed_size) and
			    not mv_compressed.empty())
			{
				// Safety budget: only attach MV if total compressed payload still fits inside max_shards UDP budget
				constexpr size_t max_total_bytes =
				        static_cast<size_t>(to_headset::spacewarp_data_shard::max_shards) *
				        to_headset::spacewarp_data_shard::max_payload_size;
				if (compressed.size() + mv_compressed.size() <= max_total_bytes - 1024u)
				{
					compressed.insert(compressed.end(), mv_compressed.begin(), mv_compressed.end());
					out_mv = to_headset::spacewarp_data_shard::residual_mv_t{
					        .width = slot.mv_width,
					        .height = slot.mv_height,
					        .bbox = slot.mv_bbox,
					        .max_abs_ndc = slot.mv_max_abs_ndc,
					        .compressed_size = static_cast<uint32_t>(mv_compressed.size()),
					        .uncompressed_size = mv_uncompressed_size,
					};
					out_flags |= spacewarp_flag_has_mv | (slot.flags & spacewarp_flag_mv_absolute);
				}
			}
		}

		encoded_depth_frame out{
		        .frame_idx = slot.frame_idx,
		        .width = slot.width,
		        .height = slot.height,
		        .near_z = slot.near_z,
		        .far_z = slot.far_z,
		        .uncompressed_size = uncompressed_size,
		        .depth_format = slot.format,
		        .compression = compression_,
		        .precision_bits = slot.precision_bits,
		        .flags = out_flags,
		        .app_delta = slot.app_delta,
		        .hands = slot.hands,
		        .overlays = slot.overlays,
		        .residual_mv = out_mv,
		        .compressed_payload = compressed,
		        .codes = pixels,
		};
		try
		{
			sink_copy(out);
		}
		catch (const std::exception & e)
		{
			U_LOG_W("depth_capture sink error: %s", e.what());
		}
	}
}

} // namespace wivrn
