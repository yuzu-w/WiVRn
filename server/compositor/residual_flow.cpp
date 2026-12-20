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

#include "residual_flow.h"

#include "util/u_logging.h"
#include "utils/wivrn_vk_bundle.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <pthread.h>

// Dispatch logic ported from FidelityFX SDK framegeneration/fsr3/internal/ffx_opticalflow.cpp
// (MIT, Copyright (C) 2026 Advanced Micro Devices, Inc.); the shaders are in shaders/ffx/.

namespace wivrn
{
namespace
{
// Binding shifts used when compiling the FFX HLSL (cmake/CompileGLSL.cmake):
// b# -> #, t# -> 16 + #, u# -> 32 + #
constexpr uint32_t bind_cb = 0;
constexpr uint32_t bind_t = 16;
constexpr uint32_t bind_u = 32;
constexpr uint32_t max_t = 3;
constexpr uint32_t max_u = 7;

constexpr uint32_t histogram_bins = 256;
constexpr uint32_t histograms_per_dim = 3;
constexpr uint32_t histogram_shifts = 3;

// cbOF in ffx_opticalflow_callbacks_hlsl.h
struct cb_of
{
	int32_t input_luma_resolution[2];
	uint32_t pyramid_level;
	uint32_t pyramid_level_count;
	uint32_t frame_index;
	uint32_t backbuffer_transfer_function;
	float min_max_luminance[2];
};

struct structure_push_constants
{
	int32_t mip_size[2];
	uint32_t grid[2];
	float flat_threshold;
	float ratio_low;
	float ratio_high;
	uint32_t pad;
};

float env_float(const char * name, float def)
{
	const char * v = std::getenv(name);
	return v and *v ? float(std::atof(v)) : def;
}

struct luma_push_constants
{
	int32_t rect[2][4];
	uint32_t luma_size[2];
	uint32_t image_size[2];
	uint32_t flip_y;
};

uint32_t align_up(uint32_t v, uint32_t a)
{
	return (v + a - 1) / a * a;
}

uint32_t div_up(uint32_t v, uint32_t d)
{
	return (v + d - 1) / d;
}

const char * pass_shader(int p)
{
	switch (p)
	{
		case 0:
			return "ffx_opticalflow_compute_luminance_pyramid_pass";
		case 1:
			return "ffx_opticalflow_generate_scd_histogram_pass";
		case 2:
			return "ffx_opticalflow_compute_scd_divergence_pass";
		case 3:
			return "ffx_opticalflow_compute_optical_flow_advanced_pass_v5";
		case 4:
			return "ffx_opticalflow_filter_optical_flow_pass_v5";
		case 5:
			return "ffx_opticalflow_scale_optical_flow_advanced_pass_v5";
	}
	return "";
}

const vk::MemoryBarrier2 compute_to_compute{
        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead | vk::AccessFlagBits2::eShaderSampledRead | vk::AccessFlagBits2::eShaderStorageWrite,
};

vk::raii::Semaphore make_timeline_semaphore(vk_bundle & vk)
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
	vk.name(*res, "residual_flow semaphore");
	return res;
}

// ---- debug output (4b.1) ----

struct debug_settings
{
	std::filesystem::path dump_dir;
	uint32_t dump_interval = 90;
	uint32_t dump_count = 20;

	debug_settings()
	{
		if (const char * v = std::getenv("WIVRN_FLOW_DUMP"); v and *v)
			dump_dir = v;
		if (const char * v = std::getenv("WIVRN_FLOW_DUMP_INTERVAL"); v and *v)
			dump_interval = std::max(1, std::atoi(v));
		if (const char * v = std::getenv("WIVRN_FLOW_DUMP_COUNT"); v and *v)
			dump_count = std::max(0, std::atoi(v));
	}
};

void write_npy(const std::filesystem::path & path, const char * descr, const std::vector<size_t> & shape, const void * data, size_t bytes)
{
	std::string shape_str = "(";
	for (size_t s: shape)
		shape_str += std::to_string(s) + ",";
	shape_str += ")";
	std::string header = std::format("{{'descr': '{}', 'fortran_order': False, 'shape': {}, }}", descr, shape_str);
	// magic(6) + version(2) + len(2) + header + '\n', padded to 64
	size_t total = 10 + header.size() + 1;
	header.append(align_up(total, 64) - total, ' ');
	header += '\n';

	std::ofstream f(path, std::ios::binary);
	const char magic[] = "\x93NUMPY\x01\x00";
	f.write(magic, 8);
	uint16_t len = header.size();
	f.write(reinterpret_cast<const char *>(&len), 2);
	f.write(header.data(), header.size());
	f.write(static_cast<const char *>(data), bytes);
}

const debug_settings & dbg()
{
	static const debug_settings d;
	return d;
}

} // namespace

residual_flow::residual_flow(vk_bundle & vk, uint32_t luma_width, uint32_t luma_height) :
        vk(vk),
        luma_w(luma_width),
        luma_h(luma_height),
        image_w(align_up(luma_width, 64)),
        image_h(align_up(luma_height, 64))
{
	flow_size[0] = {div_up(luma_w, block_size), div_up(luma_h, block_size)};
	for (uint32_t i = 1; i < num_levels; ++i)
		flow_size[i] = {(flow_size[i - 1].w + 1) / 2, (flow_size[i - 1].h + 1) / 2};

	// ---- luma pass ----
	sampler = vk::raii::Sampler(vk.device,
	                            vk::SamplerCreateInfo{
	                                    .magFilter = vk::Filter::eNearest,
	                                    .minFilter = vk::Filter::eNearest,
	                                    .mipmapMode = vk::SamplerMipmapMode::eNearest,
	                                    .addressModeU = vk::SamplerAddressMode::eClampToEdge,
	                                    .addressModeV = vk::SamplerAddressMode::eClampToEdge,
	                                    .addressModeW = vk::SamplerAddressMode::eClampToEdge,
	                            });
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
		                .descriptorType = vk::DescriptorType::eStorageImage,
		                .descriptorCount = 2,
		                .stageFlags = vk::ShaderStageFlagBits::eCompute,
		        },
		};
		luma_ds_layout = vk::raii::DescriptorSetLayout(vk.device, vk::DescriptorSetLayoutCreateInfo{
		                                                                  .bindingCount = bindings.size(),
		                                                                  .pBindings = bindings.data(),
		                                                          });
		vk::PushConstantRange range{
		        .stageFlags = vk::ShaderStageFlagBits::eCompute,
		        .size = sizeof(luma_push_constants),
		};
		luma_layout = vk::raii::PipelineLayout(vk.device, vk::PipelineLayoutCreateInfo{
		                                                          .setLayoutCount = 1,
		                                                          .pSetLayouts = &*luma_ds_layout,
		                                                          .pushConstantRangeCount = 1,
		                                                          .pPushConstantRanges = &range,
		                                                  });
		auto shader = vk.load_shader("flow_luma");
		luma_pipeline = vk::raii::Pipeline(vk.device, nullptr, vk::ComputePipelineCreateInfo{
		                                                               .stage = {
		                                                                       .stage = vk::ShaderStageFlagBits::eCompute,
		                                                                       .module = *shader,
		                                                                       .pName = "main",
		                                                               },
		                                                               .layout = *luma_layout,
		                                                       });
	}

	// ---- FFX passes: one universal layout ----
	{
		std::vector<vk::DescriptorSetLayoutBinding> bindings;
		bindings.push_back({
		        .binding = bind_cb,
		        .descriptorType = vk::DescriptorType::eUniformBufferDynamic,
		        .descriptorCount = 1,
		        .stageFlags = vk::ShaderStageFlagBits::eCompute,
		});
		for (uint32_t i = 0; i < max_t; ++i)
			bindings.push_back({
			        .binding = bind_t + i,
			        .descriptorType = vk::DescriptorType::eSampledImage,
			        .descriptorCount = 1,
			        .stageFlags = vk::ShaderStageFlagBits::eCompute,
			});
		for (uint32_t i = 0; i < max_u; ++i)
			bindings.push_back({
			        .binding = bind_u + i,
			        .descriptorType = vk::DescriptorType::eStorageImage,
			        .descriptorCount = 1,
			        .stageFlags = vk::ShaderStageFlagBits::eCompute,
			});
		ffx_ds_layout = vk::raii::DescriptorSetLayout(vk.device, vk::DescriptorSetLayoutCreateInfo{
		                                                                 .bindingCount = uint32_t(bindings.size()),
		                                                                 .pBindings = bindings.data(),
		                                                         });
		ffx_layout = vk::raii::PipelineLayout(vk.device, vk::PipelineLayoutCreateInfo{
		                                                         .setLayoutCount = 1,
		                                                         .pSetLayouts = &*ffx_ds_layout,
		                                                 });
		for (int p = 0; p < pass_count; ++p)
		{
			auto shader = vk.load_shader(pass_shader(p));
			pipelines[p] = vk::raii::Pipeline(vk.device, nullptr, vk::ComputePipelineCreateInfo{
			                                                              .stage = {
			                                                                      .stage = vk::ShaderStageFlagBits::eCompute,
			                                                                      .module = *shader,
			                                                                      .pName = "CS",
			                                                              },
			                                                              .layout = *ffx_layout,
			                                                      });
			vk.name(*pipelines[p], pass_shader(p));
		}
	}

	{
		std::array sizes{
		        vk::DescriptorPoolSize{.type = vk::DescriptorType::eCombinedImageSampler, .descriptorCount = 2},
		        vk::DescriptorPoolSize{.type = vk::DescriptorType::eStorageImage, .descriptorCount = 2 + 100 * max_u},
		        vk::DescriptorPoolSize{.type = vk::DescriptorType::eSampledImage, .descriptorCount = 100 * max_t},
		        vk::DescriptorPoolSize{.type = vk::DescriptorType::eUniformBufferDynamic, .descriptorCount = 100},
		};
		ds_pool = vk::raii::DescriptorPool(vk.device, vk::DescriptorPoolCreateInfo{
		                                                      .maxSets = 101,
		                                                      .poolSizeCount = sizes.size(),
		                                                      .pPoolSizes = sizes.data(),
		                                              });
	}

	init_resources();
	init_descriptor_sets();
	init_structure_pass();

	cmd_pool = vk::raii::CommandPool(vk.device, vk::CommandPoolCreateInfo{
	                                                    .flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer,
	                                                    .queueFamilyIndex = vk.queue.family_index,
	                                            });
	cmd = std::move(vk.device.allocateCommandBuffers({
	        .commandPool = *cmd_pool,
	        .level = vk::CommandBufferLevel::ePrimary,
	        .commandBufferCount = 1,
	})[0]);
	sem = make_timeline_semaphore(vk);
	query_pool = vk::raii::QueryPool(vk.device, vk::QueryPoolCreateInfo{
	                                                    .queryType = vk::QueryType::eTimestamp,
	                                                    .queryCount = 8,
	                                            });
	timestamp_period = vk.physical_device.getProperties().limits.timestampPeriod;

	initial_clear();

	worker = std::jthread([this](std::stop_token stop) { worker_loop(stop); });

	U_LOG_I("residual_flow: FFX optical flow initialized, luma %ux%u (image %ux%u) per eye, flow %ux%u per eye",
	        luma_w,
	        luma_h,
	        image_w,
	        image_h,
	        flow_size[0].w,
	        flow_size[0].h);
}

residual_flow::~residual_flow()
{
	worker.request_stop();
	cv.notify_all();
	if (worker.joinable())
		worker.join();
	if (sem_value > 0)
	{
		(void)vk.device.waitSemaphores(vk::SemaphoreWaitInfo{
		                                       .semaphoreCount = 1,
		                                       .pSemaphores = &*sem,
		                                       .pValues = &sem_value,
		                               },
		                               UINT64_MAX);
	}
}

bool residual_flow::verify_luma()
{
	static const bool v = [] {
		const char * e = std::getenv("WIVRN_FLOW_VERIFY");
		return not e or std::atoi(e) != 0;
	}();
	return v;
}

const std::filesystem::path & residual_flow::dump_dir()
{
	return dbg().dump_dir;
}

void residual_flow::write_npy(const std::filesystem::path & path, const char * descr, const std::vector<size_t> & shape, const void * data, size_t bytes)
{
	wivrn::write_npy(path, descr, shape, data, bytes);
}

void residual_flow::set_result_callback(result_fn fn)
{
	std::lock_guard lock(mutex);
	callback = std::move(fn);
}

void residual_flow::init_resources()
{
	auto make_image = [&](vk::Format format, uint32_t w, uint32_t h, uint32_t mips, vk::ImageUsageFlags usage, const std::string & name) {
		return image_allocation{
		        vk.device,
		        vk::ImageCreateInfo{
		                .imageType = vk::ImageType::e2D,
		                .format = format,
		                .extent = {w, h, 1},
		                .mipLevels = mips,
		                .arrayLayers = 1,
		                .samples = vk::SampleCountFlagBits::e1,
		                .tiling = vk::ImageTiling::eOptimal,
		                .usage = usage,
		                .sharingMode = vk::SharingMode::eExclusive,
		                .initialLayout = vk::ImageLayout::eUndefined,
		        },
		        VmaAllocationCreateInfo{
		                .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
		        },
		        name,
		};
	};
	auto make_view = [&](vk::Image image, vk::Format format, uint32_t mip) {
		return vk::raii::ImageView(vk.device, vk::ImageViewCreateInfo{
		                                              .image = image,
		                                              .viewType = vk::ImageViewType::e2D,
		                                              .format = format,
		                                              .subresourceRange = {
		                                                      .aspectMask = vk::ImageAspectFlagBits::eColor,
		                                                      .baseMipLevel = mip,
		                                                      .levelCount = 1,
		                                                      .baseArrayLayer = 0,
		                                                      .layerCount = 1,
		                                              },
		                                      });
	};

	const auto usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled |
	                   vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst;

	for (int p = 0; p < 2; ++p)
		for (int e = 0; e < 2; ++e)
		{
			luma[p][e] = make_image(vk::Format::eR8Uint, image_w, image_h, num_levels, usage, std::format("residual_flow luma {} {}", p, e));
			for (uint32_t l = 0; l < num_levels; ++l)
				luma_views[p][e][l].view = make_view(luma[p][e], vk::Format::eR8Uint, l);
		}

	for (int s = 0; s < 2; ++s)
		for (int e = 0; e < 2; ++e)
			for (uint32_t l = 0; l < num_levels; ++l)
			{
				flow[s][e][l] = make_image(vk::Format::eR16G16Sint, flow_size[l].w, flow_size[l].h, 1, usage, std::format("residual_flow flow {} {} {}", s, e, l));
				flow_views[s][e][l].view = make_view(flow[s][e][l], vk::Format::eR16G16Sint, 0);
			}

	for (int e = 0; e < 2; ++e)
	{
		auto & r = scd[e];
		const uint32_t hist_w = histogram_bins * histograms_per_dim * histograms_per_dim;
		r.histogram = make_image(vk::Format::eR32Uint, hist_w, 1, 1, usage, "residual_flow scd histogram");
		r.previous_histogram = make_image(vk::Format::eR32Sfloat, hist_w, 1, 1, usage, "residual_flow scd previous histogram");
		r.temp = make_image(vk::Format::eR32Uint, 3, 1, 1, usage, "residual_flow scd temp");
		r.output = make_image(vk::Format::eR32Uint, 3, 1, 1, usage, "residual_flow scd output");
		r.histogram_view = make_view(r.histogram, vk::Format::eR32Uint, 0);
		r.previous_histogram_view = make_view(r.previous_histogram, vk::Format::eR32Sfloat, 0);
		r.temp_view = make_view(r.temp, vk::Format::eR32Uint, 0);
		r.output_view = make_view(r.output, vk::Format::eR32Uint, 0);
	}

	// Constant buffer: one cbOF per pyramid level
	const auto align = std::max<vk::DeviceSize>(vk.physical_device.getProperties().limits.minUniformBufferOffsetAlignment, 16);
	constants_stride = (sizeof(cb_of) + align - 1) / align * align;
	constants = buffer_allocation{
	        vk.device,
	        vk::BufferCreateInfo{
	                .size = constants_stride * num_levels,
	                .usage = vk::BufferUsageFlagBits::eUniformBuffer,
	        },
	        VmaAllocationCreateInfo{
	                .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
	                .usage = VMA_MEMORY_USAGE_AUTO,
	                .requiredFlags = VkMemoryPropertyFlags(vk::MemoryPropertyFlagBits::eHostCoherent),
	        },
	        "residual_flow constants",
	};

	// Readback: flow level 0 of both eyes, then 2x3 uint32 scd output
	flow_bytes_per_eye = vk::DeviceSize(flow_size[0].w) * flow_size[0].h * 2 * sizeof(int16_t);
	scd_offset = align_up(2 * flow_bytes_per_eye, 16);
	projection_offset = align_up(scd_offset + 2 * 3 * sizeof(uint32_t), 256);
	projection_bytes_per_eye = vk::DeviceSize(flow_size[0].w) * flow_size[0].h * sizeof(uint32_t);
	for (int i = 0; i < 2; ++i)
	{
		readbacks[i].buffer = buffer_allocation{
		        vk.device,
		        vk::BufferCreateInfo{
		                .size = projection_offset + 2 * projection_bytes_per_eye,
		                .usage = vk::BufferUsageFlagBits::eTransferDst | vk::BufferUsageFlagBits::eStorageBuffer,
		        },
		        VmaAllocationCreateInfo{
		                .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
		                .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
		        },
		        std::format("residual_flow readback {}", i),
		};
		if (not dbg().dump_dir.empty() or verify_luma())
		{
			const vk::DeviceSize mip_bytes = vk::DeviceSize(std::max(luma_w >> dump_mip, 1u)) * std::max(luma_h >> dump_mip, 1u);
			readbacks[i].luma_dump = buffer_allocation{
			        vk.device,
			        vk::BufferCreateInfo{
			                .size = 4 * mip_bytes,
			                .usage = vk::BufferUsageFlagBits::eTransferDst,
			        },
			        VmaAllocationCreateInfo{
			                .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
			                .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
			        },
			        std::format("residual_flow luma dump {}", i),
			};
		}
	}
}

void residual_flow::init_structure_pass()
{
	std::array bindings{
	        vk::DescriptorSetLayoutBinding{
	                .binding = 0,
	                .descriptorType = vk::DescriptorType::eStorageImage,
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
	structure_ds_layout = vk::raii::DescriptorSetLayout(vk.device, vk::DescriptorSetLayoutCreateInfo{
	                                                                       .bindingCount = bindings.size(),
	                                                                       .pBindings = bindings.data(),
	                                                               });
	vk::PushConstantRange range{
	        .stageFlags = vk::ShaderStageFlagBits::eCompute,
	        .size = sizeof(structure_push_constants),
	};
	structure_layout = vk::raii::PipelineLayout(vk.device, vk::PipelineLayoutCreateInfo{
	                                                               .setLayoutCount = 1,
	                                                               .pSetLayouts = &*structure_ds_layout,
	                                                               .pushConstantRangeCount = 1,
	                                                               .pPushConstantRanges = &range,
	                                                       });
	auto shader = vk.load_shader("flow_structure");
	structure_pipeline = vk::raii::Pipeline(vk.device, nullptr, vk::ComputePipelineCreateInfo{
	                                                                    .stage = {
	                                                                            .stage = vk::ShaderStageFlagBits::eCompute,
	                                                                            .module = *shader,
	                                                                            .pName = "main",
	                                                                    },
	                                                                    .layout = *structure_layout,
	                                                            });

	std::array sizes{
	        vk::DescriptorPoolSize{.type = vk::DescriptorType::eStorageImage, .descriptorCount = 4},
	        vk::DescriptorPoolSize{.type = vk::DescriptorType::eStorageBuffer, .descriptorCount = 2},
	};
	structure_ds_pool = vk::raii::DescriptorPool(vk.device, vk::DescriptorPoolCreateInfo{
	                                                                .maxSets = 2,
	                                                                .poolSizeCount = sizes.size(),
	                                                                .pPoolSizes = sizes.data(),
	                                                        });
	std::array layouts{*structure_ds_layout, *structure_ds_layout};
	auto ds = (*vk.device).allocateDescriptorSets(vk::DescriptorSetAllocateInfo{
	        .descriptorPool = *structure_ds_pool,
	        .descriptorSetCount = layouts.size(),
	        .pSetLayouts = layouts.data(),
	});
	for (int p = 0; p < 2; ++p)
	{
		structure_ds[p] = ds[p];
		std::array images{
		        vk::DescriptorImageInfo{.imageView = *luma_views[p][0][1], .imageLayout = vk::ImageLayout::eGeneral},
		        vk::DescriptorImageInfo{.imageView = *luma_views[p][1][1], .imageLayout = vk::ImageLayout::eGeneral},
		};
		vk::DescriptorBufferInfo buffer{
		        .buffer = vk::Buffer(readbacks[p].buffer),
		        .offset = projection_offset,
		        .range = 2 * projection_bytes_per_eye,
		};
		vk.device.updateDescriptorSets(
		        std::array{
		                vk::WriteDescriptorSet{
		                        .dstSet = structure_ds[p],
		                        .dstBinding = 0,
		                        .descriptorCount = 2,
		                        .descriptorType = vk::DescriptorType::eStorageImage,
		                        .pImageInfo = images.data(),
		                },
		                vk::WriteDescriptorSet{
		                        .dstSet = structure_ds[p],
		                        .dstBinding = 1,
		                        .descriptorCount = 1,
		                        .descriptorType = vk::DescriptorType::eStorageBuffer,
		                        .pBufferInfo = &buffer,
		                },
		        },
		        {});
	}
}

void residual_flow::init_descriptor_sets()
{
	{
		auto ds = vk.device.allocateDescriptorSets({
		        .descriptorPool = *ds_pool,
		        .descriptorSetCount = 1,
		        .pSetLayouts = &*luma_ds_layout,
		});
		luma_ds = ds[0].release();
	}

	struct set_desc
	{
		std::array<vk::ImageView, max_t> t{};
		std::array<vk::ImageView, max_u> u{};
	};

	std::vector<vk::DescriptorSetLayout> layouts;
	std::vector<std::pair<vk::DescriptorSet *, set_desc>> descs;

	for (int p = 0; p < 2; ++p)
	{
		for (int e = 0; e < 2; ++e)
		{
			auto & s = sets[p][e];
			auto & cur = luma_views[p][e];
			auto & prev = luma_views[1 - p][e];
			auto & r = scd[e];

			set_desc d;
			for (uint32_t l = 0; l < num_levels; ++l)
				d.u[l] = *cur[l];
			descs.emplace_back(&s.pyramid, d);

			d = {};
			d.t[0] = *cur[0];
			d.u[0] = *r.histogram_view;
			descs.emplace_back(&s.scd_histogram, d);

			d = {};
			d.u[0] = *r.histogram_view;
			d.u[1] = *r.previous_histogram_view;
			d.u[2] = *r.temp_view;
			d.u[3] = *r.output_view;
			descs.emplace_back(&s.scd_divergence, d);

			for (uint32_t l = 0; l < num_levels; ++l)
			{
				// FFX: A = (isOddFrame != isOddLevel) ? flow2 : flow1, with isOddFrame fixed to false
				const int a = (l & 1) ? 1 : 0;
				const int b = 1 - a;

				d = {};
				d.t[0] = *cur[l];
				d.t[1] = *prev[l];
				d.u[0] = *flow_views[a][e][l];
				d.u[1] = *r.output_view;
				descs.emplace_back(&s.search[l], d);

				d = {};
				d.t[0] = *flow_views[a][e][l];
				d.u[0] = *flow_views[b][e][l];
				descs.emplace_back(&s.filter[l], d);

				if (l > 0)
				{
					d = {};
					d.t[0] = *cur[l];
					d.t[1] = *prev[l];
					d.t[2] = *flow_views[b][e][l];
					d.u[0] = *flow_views[b][e][l - 1];
					d.u[1] = *r.output_view;
					descs.emplace_back(&s.scale[l], d);
				}
			}
		}
	}

	layouts.assign(descs.size(), *ffx_ds_layout);
	auto allocated = vk.device.allocateDescriptorSets({
	        .descriptorPool = *ds_pool,
	        .descriptorSetCount = uint32_t(layouts.size()),
	        .pSetLayouts = layouts.data(),
	});

	std::vector<vk::WriteDescriptorSet> writes;
	std::vector<vk::DescriptorImageInfo> infos;
	infos.reserve(descs.size() * (max_t + max_u));
	vk::DescriptorBufferInfo cb_info{
	        .buffer = constants,
	        .offset = 0,
	        .range = sizeof(cb_of),
	};
	for (size_t i = 0; i < descs.size(); ++i)
	{
		vk::DescriptorSet ds = allocated[i].release();
		*descs[i].first = ds;
		const auto & d = descs[i].second;
		writes.push_back({
		        .dstSet = ds,
		        .dstBinding = bind_cb,
		        .descriptorCount = 1,
		        .descriptorType = vk::DescriptorType::eUniformBufferDynamic,
		        .pBufferInfo = &cb_info,
		});
		for (uint32_t j = 0; j < max_t; ++j)
		{
			if (not d.t[j])
				continue;
			infos.push_back({.imageView = d.t[j], .imageLayout = vk::ImageLayout::eGeneral});
			writes.push_back({
			        .dstSet = ds,
			        .dstBinding = bind_t + j,
			        .descriptorCount = 1,
			        .descriptorType = vk::DescriptorType::eSampledImage,
			        .pImageInfo = &infos.back(),
			});
		}
		for (uint32_t j = 0; j < max_u; ++j)
		{
			if (not d.u[j])
				continue;
			infos.push_back({.imageView = d.u[j], .imageLayout = vk::ImageLayout::eGeneral});
			writes.push_back({
			        .dstSet = ds,
			        .dstBinding = bind_u + j,
			        .descriptorCount = 1,
			        .descriptorType = vk::DescriptorType::eStorageImage,
			        .pImageInfo = &infos.back(),
			});
		}
	}
	vk.device.updateDescriptorSets(writes, {});

	// luma output images (both parities are written through push constants selecting the set below)
}

void residual_flow::initial_clear()
{
	// Transition everything to GENERAL and clear the scene change state, once.
	vk::raii::CommandPool pool(vk.device, vk::CommandPoolCreateInfo{
	                                              .flags = vk::CommandPoolCreateFlagBits::eTransient,
	                                              .queueFamilyIndex = vk.queue.family_index,
	                                      });
	auto c = std::move(vk.device.allocateCommandBuffers({
	        .commandPool = *pool,
	        .level = vk::CommandBufferLevel::ePrimary,
	        .commandBufferCount = 1,
	})[0]);
	c.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});

	std::vector<vk::ImageMemoryBarrier2> barriers;
	auto add = [&](vk::Image image, uint32_t mips) {
		barriers.push_back({
		        .srcStageMask = vk::PipelineStageFlagBits2::eNone,
		        .dstStageMask = vk::PipelineStageFlagBits2::eClear,
		        .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
		        .oldLayout = vk::ImageLayout::eUndefined,
		        .newLayout = vk::ImageLayout::eGeneral,
		        .image = image,
		        .subresourceRange = {
		                .aspectMask = vk::ImageAspectFlagBits::eColor,
		                .levelCount = mips,
		                .layerCount = 1,
		        },
		});
	};
	for (auto & p: luma)
		for (auto & i: p)
			add(i, num_levels);
	for (auto & s: flow)
		for (auto & e: s)
			for (auto & i: e)
				add(i, 1);
	for (auto & r: scd)
	{
		add(r.histogram, 1);
		add(r.previous_histogram, 1);
		add(r.temp, 1);
		add(r.output, 1);
	}
	c.pipelineBarrier2({
	        .imageMemoryBarrierCount = uint32_t(barriers.size()),
	        .pImageMemoryBarriers = barriers.data(),
	});

	const vk::ImageSubresourceRange all{
	        .aspectMask = vk::ImageAspectFlagBits::eColor,
	        .levelCount = VK_REMAINING_MIP_LEVELS,
	        .layerCount = 1,
	};
	const vk::ClearColorValue zero_u{.uint32 = std::array<uint32_t, 4>{0, 0, 0, 0}};
	const vk::ClearColorValue zero_f{.float32 = std::array<float, 4>{0, 0, 0, 0}};
	for (auto & p: luma)
		for (auto & i: p)
			c.clearColorImage(vk::Image(i), vk::ImageLayout::eGeneral, zero_u, all);
	for (auto & s: flow)
		for (auto & e: s)
			for (auto & i: e)
				c.clearColorImage(vk::Image(i), vk::ImageLayout::eGeneral, zero_u, all);
	for (auto & r: scd)
	{
		c.clearColorImage(vk::Image(r.histogram), vk::ImageLayout::eGeneral, zero_u, all);
		c.clearColorImage(vk::Image(r.previous_histogram), vk::ImageLayout::eGeneral, zero_f, all);
		c.clearColorImage(vk::Image(r.temp), vk::ImageLayout::eGeneral, zero_u, all);
		c.clearColorImage(vk::Image(r.output), vk::ImageLayout::eGeneral, zero_u, all);
	}
	c.pipelineBarrier2({
	        .memoryBarrierCount = 1,
	        .pMemoryBarriers = std::array{vk::MemoryBarrier2{
	                .srcStageMask = vk::PipelineStageFlagBits2::eClear,
	                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
	                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
	                .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead | vk::AccessFlagBits2::eShaderStorageWrite | vk::AccessFlagBits2::eShaderSampledRead,
	        }}
	                                   .data(),
	});
	c.end();

	vk::raii::Fence fence(vk.device, vk::FenceCreateInfo{});
	{
		vk::CommandBufferSubmitInfo cmd_info{.commandBuffer = *c};
		std::unique_lock lock{vk.queue.mutex};
		vk.queue.queue.submit2(vk::SubmitInfo2{
		                               .commandBufferInfoCount = 1,
		                               .pCommandBufferInfos = &cmd_info,
		                       },
		                       *fence);
	}
	(void)vk.device.waitForFences(*fence, true, UINT64_MAX);
}

bool residual_flow::record_luma(vk::raii::CommandBuffer & main_cmd,
                                uint64_t frame_idx,
                                const std::array<vk::ImageView, 2> & src,
                                const std::array<xrt_rect, 2> & src_rect,
                                bool flip_y,
                                const std::array<flow_pose, 2> & pose,
                                const std::array<flow_fov, 2> & fov,
                                std::vector<flow_overlay> overlays)
{
	pending = false;

	// The previous flow must be finished on the GPU (it reads the luma image we are about to
	// overwrite) and its readback slot must be free.
	// Skipping is fine: the next frame is compared with the last processed one (the gap is
	// visible in result::prev_frame_idx).
	if (sem.getCounterValue() < sem_value or readback_busy[parity])
		return false;

	if (need_reset)
	{
		frame_counter = 0;
		last_frame = 0;
	}

	std::array src_info{
	        vk::DescriptorImageInfo{.sampler = *sampler, .imageView = src[0], .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal},
	        vk::DescriptorImageInfo{.sampler = *sampler, .imageView = src[1], .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal},
	};
	std::array dst_info{
	        vk::DescriptorImageInfo{.imageView = *luma_views[parity][0][0], .imageLayout = vk::ImageLayout::eGeneral},
	        vk::DescriptorImageInfo{.imageView = *luma_views[parity][1][0], .imageLayout = vk::ImageLayout::eGeneral},
	};
	vk.device.updateDescriptorSets(
	        std::array{
	                vk::WriteDescriptorSet{
	                        .dstSet = luma_ds,
	                        .dstBinding = 0,
	                        .descriptorCount = 2,
	                        .descriptorType = vk::DescriptorType::eCombinedImageSampler,
	                        .pImageInfo = src_info.data(),
	                },
	                vk::WriteDescriptorSet{
	                        .dstSet = luma_ds,
	                        .dstBinding = 1,
	                        .descriptorCount = 2,
	                        .descriptorType = vk::DescriptorType::eStorageImage,
	                        .pImageInfo = dst_info.data(),
	                },
	        },
	        {});

	luma_push_constants pc{};
	for (int e = 0; e < 2; ++e)
	{
		pc.rect[e][0] = src_rect[e].offset.w;
		pc.rect[e][1] = src_rect[e].offset.h;
		pc.rect[e][2] = src_rect[e].extent.w;
		pc.rect[e][3] = src_rect[e].extent.h;
	}
	pc.luma_size[0] = luma_w;
	pc.luma_size[1] = luma_h;
	pc.image_size[0] = image_w;
	pc.image_size[1] = image_h;
	pc.flip_y = flip_y;

	main_cmd.resetQueryPool(*query_pool, parity * 4, 4);
	// WAR against the previous flow submission (already complete, see above, but keep the
	// dependency explicit for validation).
	main_cmd.pipelineBarrier2({
	        .memoryBarrierCount = 1,
	        .pMemoryBarriers = &compute_to_compute,
	});
	main_cmd.writeTimestamp2(vk::PipelineStageFlagBits2::eTopOfPipe, *query_pool, parity * 4 + 0);
	main_cmd.bindPipeline(vk::PipelineBindPoint::eCompute, *luma_pipeline);
	main_cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *luma_layout, 0, luma_ds, {});
	main_cmd.pushConstants<luma_push_constants>(*luma_layout, vk::ShaderStageFlagBits::eCompute, 0, pc);
	main_cmd.dispatch(div_up(image_w, 16), div_up(image_h, 16), 2);
	main_cmd.writeTimestamp2(vk::PipelineStageFlagBits2::eComputeShader, *query_pool, parity * 4 + 1);

	pending = true;
	pending_frame = frame_idx;
	pending_pose = pose;
	pending_fov = fov;
	pending_overlays = std::move(overlays);
	return true;
}

void residual_flow::submit(vk::Semaphore wait_sem, uint64_t wait_value)
{
	if (not pending)
		return;
	pending = false;

	const uint32_t p = parity;
	auto & rb = readbacks[p];

	// Constants
	{
		auto * base = constants.data<uint8_t>();
		for (uint32_t l = 0; l < num_levels; ++l)
		{
			cb_of c{
			        .input_luma_resolution = {int32_t(luma_w), int32_t(luma_h)},
			        .pyramid_level = l,
			        .pyramid_level_count = num_levels,
			        .frame_index = frame_counter,
			        .backbuffer_transfer_function = 0,
			        .min_max_luminance = {0, 1},
			};
			std::memcpy(base + l * constants_stride, &c, sizeof(c));
		}
	}

	cmd.reset();
	cmd.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
	cmd.writeTimestamp2(vk::PipelineStageFlagBits2::eTopOfPipe, *query_pool, p * 4 + 2);

	auto barrier = [&] {
		cmd.pipelineBarrier2({
		        .memoryBarrierCount = 1,
		        .pMemoryBarriers = &compute_to_compute,
		});
	};
	auto bind = [&](int pass_id, vk::DescriptorSet ds, uint32_t level) {
		cmd.bindPipeline(vk::PipelineBindPoint::eCompute, *pipelines[pass_id]);
		uint32_t offset = level * constants_stride;
		cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *ffx_layout, 0, ds, offset);
	};

	if (need_reset)
	{
		// FFX resets the scene change state; frame_index 0 also forces "scene changed" for 5 frames.
		const vk::ImageSubresourceRange all{
		        .aspectMask = vk::ImageAspectFlagBits::eColor,
		        .levelCount = 1,
		        .layerCount = 1,
		};
		cmd.pipelineBarrier2({
		        .memoryBarrierCount = 1,
		        .pMemoryBarriers = std::array{vk::MemoryBarrier2{
		                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
		                .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
		                .dstStageMask = vk::PipelineStageFlagBits2::eClear,
		                .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
		        }}
		                                   .data(),
		});
		const vk::ClearColorValue zero_u{.uint32 = std::array<uint32_t, 4>{0, 0, 0, 0}};
		const vk::ClearColorValue zero_f{.float32 = std::array<float, 4>{0, 0, 0, 0}};
		for (auto & r: scd)
		{
			cmd.clearColorImage(vk::Image(r.histogram), vk::ImageLayout::eGeneral, zero_u, all);
			cmd.clearColorImage(vk::Image(r.previous_histogram), vk::ImageLayout::eGeneral, zero_f, all);
			cmd.clearColorImage(vk::Image(r.temp), vk::ImageLayout::eGeneral, zero_u, all);
			cmd.clearColorImage(vk::Image(r.output), vk::ImageLayout::eGeneral, zero_u, all);
		}
		cmd.pipelineBarrier2({
		        .memoryBarrierCount = 1,
		        .pMemoryBarriers = std::array{vk::MemoryBarrier2{
		                .srcStageMask = vk::PipelineStageFlagBits2::eClear,
		                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
		                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
		                .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead | vk::AccessFlagBits2::eShaderStorageWrite,
		        }}
		                                   .data(),
		});
	}

	// Luma pyramid (SPD, 6 mips in one pass, 64x64 tiles)
	barrier();
	for (int e = 0; e < 2; ++e)
	{
		bind(pass_pyramid, sets[p][e].pyramid, 0);
		cmd.dispatch(div_up(image_w, 64), div_up(image_h, 64), 1);
	}

	// Block reliability on luma mip 1 of the current frame, written straight to the readback buffer
	{
		static const structure_push_constants spc_template{
		        .flat_threshold = env_float("WIVRN_FLOW_FLAT", 4.0f),
		        .ratio_low = env_float("WIVRN_FLOW_EDGE_LOW", 0.05f),
		        .ratio_high = env_float("WIVRN_FLOW_EDGE_HIGH", 0.25f),
		};
		structure_push_constants spc = spc_template;
		spc.mip_size[0] = int32_t(std::max((luma_w + 1) / 2, 1u));
		spc.mip_size[1] = int32_t(std::max((luma_h + 1) / 2, 1u));
		spc.grid[0] = flow_size[0].w;
		spc.grid[1] = flow_size[0].h;
		barrier(); // reads luma mip 1 written by the pyramid
		cmd.bindPipeline(vk::PipelineBindPoint::eCompute, *structure_pipeline);
		cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *structure_layout, 0, structure_ds[p], {});
		cmd.pushConstants<structure_push_constants>(*structure_layout, vk::ShaderStageFlagBits::eCompute, 0, spc);
		cmd.dispatch(flow_size[0].w, flow_size[0].h, 2);
	}

	// Scene change detection
	for (int e = 0; e < 2; ++e)
	{
		bind(pass_scd_histogram, sets[p][e].scd_histogram, 0);
		const uint32_t strata_width = (luma_w / 4) / histograms_per_dim;
		cmd.dispatch(div_up(strata_width, 32), 16, histograms_per_dim * histograms_per_dim);
	}
	barrier();
	for (int e = 0; e < 2; ++e)
	{
		bind(pass_scd_divergence, sets[p][e].scd_divergence, 0);
		cmd.dispatch(histograms_per_dim * histograms_per_dim, histogram_shifts, 1);
	}
	barrier();

	// Coarse to fine search
	for (int l = num_levels - 1; l >= 0; --l)
	{
		const uint32_t w = std::max(luma_w >> l, 1u);
		const uint32_t h = std::max(luma_h >> l, 1u);
		for (int e = 0; e < 2; ++e)
		{
			bind(pass_search, sets[p][e].search[l], l);
			cmd.dispatch(div_up(div_up(w, 4) * 16, 64), div_up(h, 16), 1);
		}
		barrier();
		for (int e = 0; e < 2; ++e)
		{
			bind(pass_filter, sets[p][e].filter[l], l);
			cmd.dispatch(div_up(flow_size[l].w, 16), div_up(flow_size[l].h, 4), 1);
		}
		barrier();
		if (l > 0)
		{
			for (int e = 0; e < 2; ++e)
			{
				bind(pass_scale, sets[p][e].scale[l], l);
				cmd.dispatch(div_up(flow_size[l - 1].w, 4), div_up(flow_size[l - 1].h, 4), 1);
			}
			barrier();
		}
	}

	cmd.writeTimestamp2(vk::PipelineStageFlagBits2::eComputeShader, *query_pool, p * 4 + 3);

	// Readback: final flow is the filter output of level 0, in set B(0) = flow1 (index 1)
	cmd.pipelineBarrier2({
	        .memoryBarrierCount = 1,
	        .pMemoryBarriers = std::array{vk::MemoryBarrier2{
	                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
	                .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
	                .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
	                .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
	        }}
	                                   .data(),
	});
	for (int e = 0; e < 2; ++e)
	{
		cmd.copyImageToBuffer(vk::Image(flow[1][e][0]),
		                      vk::ImageLayout::eGeneral,
		                      vk::Buffer(rb.buffer),
		                      vk::BufferImageCopy{
		                              .bufferOffset = e * flow_bytes_per_eye,
		                              .imageSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = 1},
		                              .imageExtent = {flow_size[0].w, flow_size[0].h, 1},
		                      });
		cmd.copyImageToBuffer(vk::Image(scd[e].output),
		                      vk::ImageLayout::eGeneral,
		                      vk::Buffer(rb.buffer),
		                      vk::BufferImageCopy{
		                              .bufferOffset = scd_offset + e * 3 * sizeof(uint32_t),
		                              .imageSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = 1},
		                              .imageExtent = {3, 1, 1},
		                      });
	}
	rb.has_luma_dump = false;
	if (rb.luma_dump and pending_frame % dbg().dump_interval == 0)
	{
		// Touch <dump dir>/again to get another series without restarting the server
		std::error_code ec;
		const auto again = dbg().dump_dir / "again";
		if (std::filesystem::remove(again, ec))
		{
			U_LOG_I("residual_flow: %s found, dumping %u more frames", again.c_str(), dbg().dump_count);
			dumps_requested = 0;
		}
	}
	if (rb.luma_dump and not dbg().dump_dir.empty() and dumps_requested < dbg().dump_count and pending_frame % dbg().dump_interval == 0)
	{
		++dumps_requested;
		rb.has_luma_dump = true;
	}
	rb.has_luma = rb.luma_dump and (rb.has_luma_dump or verify_luma());
	if (rb.has_luma)
	{
		const uint32_t mw = std::max(luma_w >> dump_mip, 1u), mh = std::max(luma_h >> dump_mip, 1u);
		for (int c = 0; c < 2; ++c)
			for (int e = 0; e < 2; ++e)
				cmd.copyImageToBuffer(vk::Image(luma[c == 0 ? p : 1 - p][e]),
				                      vk::ImageLayout::eGeneral,
				                      vk::Buffer(rb.luma_dump),
				                      vk::BufferImageCopy{
				                              .bufferOffset = vk::DeviceSize(c * 2 + e) * mw * mh,
				                              .imageSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor, .mipLevel = dump_mip, .layerCount = 1},
				                              .imageExtent = {mw, mh, 1},
				                      });
	}
	cmd.pipelineBarrier2({
	        .memoryBarrierCount = 1,
	        .pMemoryBarriers = std::array{vk::MemoryBarrier2{
	                .srcStageMask = vk::PipelineStageFlagBits2::eCopy | vk::PipelineStageFlagBits2::eComputeShader,
	                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite | vk::AccessFlagBits2::eShaderStorageWrite,
	                .dstStageMask = vk::PipelineStageFlagBits2::eHost,
	                .dstAccessMask = vk::AccessFlagBits2::eHostRead,
	        }}
	                                   .data(),
	});
	cmd.end();

	rb.sem_value = ++sem_value;
	rb.res = result{
	        .frame_idx = pending_frame,
	        .prev_frame_idx = last_frame,
	        .luma_width = luma_w,
	        .luma_height = luma_h,
	        .width = flow_size[0].w,
	        .height = flow_size[0].h,
	        .pose = pending_pose,
	        .prev_pose = last_pose,
	        .fov = pending_fov,
	        .prev_fov = last_fov,
	        .frames_since_reset = frame_counter,
	};
	rb.res.overlays = std::move(pending_overlays);

	{
		vk::SemaphoreSubmitInfo wait_info{
		        .semaphore = wait_sem,
		        .value = wait_value,
		        .stageMask = vk::PipelineStageFlagBits2::eComputeShader,
		};
		vk::SemaphoreSubmitInfo signal_info{
		        .semaphore = *sem,
		        .value = rb.sem_value,
		        .stageMask = vk::PipelineStageFlagBits2::eAllCommands,
		};
		vk::CommandBufferSubmitInfo cmd_info{.commandBuffer = *cmd};
		std::unique_lock lock{vk.queue.mutex};
		vk.queue.queue.submit2(vk::SubmitInfo2{
		        .waitSemaphoreInfoCount = 1,
		        .pWaitSemaphoreInfos = &wait_info,
		        .commandBufferInfoCount = 1,
		        .pCommandBufferInfos = &cmd_info,
		        .signalSemaphoreInfoCount = 1,
		        .pSignalSemaphoreInfos = &signal_info,
		});
	}

	readback_busy[p] = true;
	{
		std::lock_guard lock(mutex);
		queue.push_back(p);
	}
	cv.notify_all();

	need_reset = false;
	last_frame = pending_frame;
	last_pose = pending_pose;
	last_fov = pending_fov;
	++frame_counter;
	parity ^= 1;
}

void residual_flow::worker_loop(std::stop_token stop)
{
	pthread_setname_np(pthread_self(), "residual_flow");

	const debug_settings & settings = dbg();
	if (not settings.dump_dir.empty())
	{
		std::error_code ec;
		std::filesystem::create_directories(settings.dump_dir, ec);
		U_LOG_I("residual_flow: dumping every %u frames (max %u) to %s", settings.dump_interval, settings.dump_count, settings.dump_dir.c_str());
	}

	// Statistics over ~2 s
	struct
	{
		uint32_t frames = 0;
		uint32_t gaps = 0;
		uint32_t scene_change = 0;
		double luma_us = 0, flow_us = 0, max_flow_us = 0;
		double nonzero = 0, mean_mag = 0;
		int max_mag = 0;
		int64_t start_ns = 0;
	} st;

	while (not stop.stop_requested())
	{
		size_t idx;
		{
			std::unique_lock lock(mutex);
			cv.wait(lock, stop, [&] { return not queue.empty(); });
			if (stop.stop_requested())
				break;
			idx = queue.front();
			queue.pop_front();
		}
		auto & rb = readbacks[idx];

		auto r = vk.device.waitSemaphores(vk::SemaphoreWaitInfo{
		                                          .semaphoreCount = 1,
		                                          .pSemaphores = &*sem,
		                                          .pValues = &rb.sem_value,
		                                  },
		                                  1'000'000'000);
		if (r != vk::Result::eSuccess)
		{
			U_LOG_W("residual_flow: GPU timeout for frame %lu", (unsigned long)rb.res.frame_idx);
			readback_busy[idx] = false;
			continue;
		}

		vmaInvalidateAllocation(vk_allocator::instance(), rb.buffer, 0, VK_WHOLE_SIZE);
		auto * data = rb.buffer.data<uint8_t>();
		auto & res = rb.res;
		res.flow[0] = reinterpret_cast<const int16_t *>(data);
		res.flow[1] = reinterpret_cast<const int16_t *>(data + flow_bytes_per_eye);
		res.dumped = rb.has_luma_dump;
		if (rb.has_luma)
		{
			vmaInvalidateAllocation(vk_allocator::instance(), rb.luma_dump, 0, VK_WHOLE_SIZE);
			const uint32_t mw = std::max(luma_w >> dump_mip, 1u), mh = std::max(luma_h >> dump_mip, 1u);
			const auto * l = rb.luma_dump.data<uint8_t>();
			res.cur_luma = {l, l + size_t(mw) * mh};
			res.prev_luma = {l + 2 * size_t(mw) * mh, l + 3 * size_t(mw) * mh};
			res.luma_mip_width = mw;
			res.luma_mip_height = mh;
		}
		else
		{
			res.cur_luma = {};
			res.prev_luma = {};
		}
		res.projection[0] = reinterpret_cast<const uint32_t *>(data + projection_offset);
		res.projection[1] = reinterpret_cast<const uint32_t *>(data + projection_offset + projection_bytes_per_eye);
		const auto * scd_out = reinterpret_cast<const uint32_t *>(data + scd_offset);
		for (int e = 0; e < 2; ++e)
		{
			res.scd_value[e] = std::bit_cast<float>(scd_out[e * 3 + 0]);
			res.scd_history[e] = scd_out[e * 3 + 1];
		}

		{
			auto [qr, values] = query_pool.getResults<uint64_t>(idx * 4, 4, 4 * sizeof(uint64_t), sizeof(uint64_t), vk::QueryResultFlagBits::e64);
			if (qr == vk::Result::eSuccess and values.size() == 4)
			{
				res.luma_gpu_us = (values[1] - values[0]) * timestamp_period / 1e3;
				res.flow_gpu_us = (values[3] - values[2]) * timestamp_period / 1e3;
			}
		}

		// Statistics
		{
			const size_t n = size_t(res.width) * res.height;
			size_t nz = 0;
			double mag = 0;
			int mx = 0;
			for (int e = 0; e < 2; ++e)
			{
				const int16_t * f = res.flow[e];
				for (size_t i = 0; i < n; ++i)
				{
					const int x = f[2 * i], y = f[2 * i + 1];
					if (x or y)
					{
						++nz;
						const double m = std::sqrt(double(x * x + y * y));
						mag += m;
						mx = std::max(mx, std::max(std::abs(x), std::abs(y)));
					}
				}
			}
			if (st.frames == 0)
				st.start_ns = std::chrono::steady_clock::now().time_since_epoch().count();
			++st.frames;
			if (res.prev_frame_idx == 0 or res.frame_idx != res.prev_frame_idx + 1)
				++st.gaps;
			if ((res.scd_history[0] | res.scd_history[1]) & 1)
				++st.scene_change;
			st.luma_us += res.luma_gpu_us;
			st.flow_us += res.flow_gpu_us;
			st.max_flow_us = std::max<double>(st.max_flow_us, res.flow_gpu_us);
			st.nonzero += double(nz) / (2 * n);
			st.mean_mag += nz ? mag / nz : 0;
			st.max_mag = std::max(st.max_mag, mx);

			const int64_t now = std::chrono::steady_clock::now().time_since_epoch().count();
			if (now - st.start_ns > 2'000'000'000)
			{
				U_LOG_I("residual_flow: frames=%u gaps=%u scd=%u gpu luma=%.0fus flow=%.0fus (max %.0f) nonzero=%.1f%% mean|v|=%.1fpx max|v|=%dpx",
				        st.frames,
				        st.gaps,
				        st.scene_change,
				        st.luma_us / st.frames,
				        st.flow_us / st.frames,
				        st.max_flow_us,
				        100 * st.nonzero / st.frames,
				        st.mean_mag / st.frames,
				        st.max_mag);
				st = {};
			}
		}

		// Dump
		if (rb.has_luma_dump)
		{
			const auto stem = std::format("{:08}_prev_{:08}", res.frame_idx, res.prev_frame_idx);
			write_npy(settings.dump_dir / ("flow_" + stem + ".npy"), "<i2", {2, res.height, res.width, 2}, data, 2 * flow_bytes_per_eye);
			write_npy(settings.dump_dir / ("proj_" + stem + ".npy"), "<u4", {2, res.height, res.width}, data + projection_offset, 2 * projection_bytes_per_eye);
			const size_t mw = std::max(luma_w >> dump_mip, 1u), mh = std::max(luma_h >> dump_mip, 1u);
			vmaInvalidateAllocation(vk_allocator::instance(), rb.luma_dump, 0, VK_WHOLE_SIZE);
			// [cur/prev][eye][h][w]
			write_npy(settings.dump_dir / ("luma_" + stem + ".npy"), "|u1", {2, 2, mh, mw}, rb.luma_dump.data(), 4 * mw * mh);
			U_LOG_I("residual_flow: dumped frame %lu", (unsigned long)res.frame_idx);
		}

		// Called without the lock: the residual step takes a few ms and submit() must not wait
		result_fn fn;
		{
			std::lock_guard lock(mutex);
			fn = callback;
		}
		if (fn)
		{
			try
			{
				fn(res);
			}
			catch (std::exception & e)
			{
				U_LOG_W("residual_flow: result callback failed: %s", e.what());
			}
		}

		readback_busy[idx] = false;
	}
}

} // namespace wivrn
