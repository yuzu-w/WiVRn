// SPDX-License-Identifier: GPL-3.0-or-later
#include "flow_ncnn.h"
#include "wivrn-flow-ncnn_shaders.h"

#include <command.h>
#include <gpu.h>
#include <net.h>
#include <pipeline.h>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <sstream>
#include <stdexcept>

// The SIMPLEVK distribution supplies Vulkan types but no loader prototypes.
#if NCNN_SIMPLEVK
extern "C" void vkGetPhysicalDeviceProperties2(VkPhysicalDevice, VkPhysicalDeviceProperties2 *);
#endif

namespace wivrn::flow
{
namespace
{
constexpr bool supported_feature_width(int w)
{
	return w == 32 || w == 40 || w == 48;
}

class searaft_corr final : public ncnn::Layer
{
	// Each layer in this static graph always has the same strides and storage.
	mutable std::unique_ptr<ncnn::Pipeline> pipeline;

public:
	searaft_corr()
	{
		one_blob_only = support_inplace = support_packing = support_vulkan_packing = false;
		support_vulkan = support_fp16_storage = true;
	}

	int forward(const std::vector<ncnn::VkMat> & in, std::vector<ncnn::VkMat> & out, ncnn::VkCompute & cmd, const ncnn::Option & opt) const override
	{
		if (in.size() != 6 || out.size() != 1)
			return -1;
		const auto & f = in[0];
		if (!supported_feature_width(f.w) || (f.elemsize != 2 && f.elemsize != 4) || f.c <= 0 || f.c > 256)
			return -1;
		for (int i = 0; i < 6; ++i)
		{
			const int side = f.w >> ((i >= 2 && i <= 4) ? i - 1 : 0);
			if (in[i].elemsize != f.elemsize || in[i].elempack != 1 || in[i].w != side ||
			    in[i].h != side || in[i].c != (i == 5 ? 2 : f.c))
				return -1;
		}
		auto & top = out[0];
		top.create(f.w, f.h, 324, f.elemsize, 1, opt.blob_vkallocator);
		if (top.empty())
			return -100;
		if (!pipeline)
		{
			auto p = std::make_unique<ncnn::Pipeline>(vkdev);
			p->set_local_size_xyz(64, 1, 1);
			std::vector<ncnn::vk_specialization_type> specs(17);
			specs[0].i = f.h;
			specs[1].i = f.w;
			specs[2].i = f.c;
			specs[3].f = 1.f / std::sqrt(float(f.c));
			for (int i = 2; i <= 4; ++i)
			{
				specs[2 * i].i = in[i].h;
				specs[2 * i + 1].i = in[i].w;
			}
			for (int i = 0; i < 6; ++i)
				specs[10 + i].i = int(in[i].cstep);
			specs[16].i = int(top.cstep);
			const auto & spv = shaders.at(f.elemsize == 2 ? "searaft_corr_fp16" : "searaft_corr_fp32");
			if (p->create(spv.data(), spv.size() * sizeof(uint32_t), specs) != 0)
				return -1;
			pipeline = std::move(p);
		}
		auto bindings = in;
		bindings.push_back(top);
		ncnn::VkMat dispatcher;
		dispatcher.w = f.w * 64;
		dispatcher.h = f.h;
		dispatcher.c = 1;
		cmd.record_pipeline(pipeline.get(), bindings, {}, dispatcher);
		return 0;
	}
};

struct gpu_instance
{
	gpu_instance()
	{
		if (ncnn::create_gpu_instance() != 0)
			throw std::runtime_error("ncnn Vulkan initialization failed");
	}
	~gpu_instance()
	{
		ncnn::destroy_gpu_instance();
	}
};

int device_index(const device_uuid & uuid)
{
	static gpu_instance instance;
	for (int i = 0; i < ncnn::get_gpu_count(); ++i)
	{
		const auto & gpu = ncnn::get_gpu_info(i);
		VkPhysicalDeviceIDProperties id{};
		id.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
		VkPhysicalDeviceProperties2 properties{};
		properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
		properties.pNext = &id;
		vkGetPhysicalDeviceProperties2(gpu.physicalDevice(), &properties);
		if (std::ranges::equal(uuid, id.deviceUUID))
			return i;
	}
	throw std::runtime_error("ncnn cannot find compositor GPU by UUID");
}
} // namespace

// Each exported flow/info channel is reshaped to [64, H/8, W/8] before
// the final PixelShuffle. Validate the graph, independent of its directory name.
model_info inspect_model(const std::filesystem::path & directory)
{
	std::ifstream file(directory / "model.ncnn.param");
	if (!file)
		throw std::runtime_error("cannot read model.ncnn.param in " + directory.string());
	model_info info;
	int planes = 0;
	for (std::string line; std::getline(file, line);)
	{
		if (line.starts_with("SeaRaftCorr "))
			++info.iterations;
		if (!line.starts_with("Reshape "))
			continue;
		std::istringstream fields(line);
		int w = 0, h = 0, c = 0;
		for (std::string token; fields >> token;)
		{
			if (token.starts_with("0="))
				w = std::stoi(token.substr(2));
			if (token.starts_with("1="))
				h = std::stoi(token.substr(2));
			if (token.starts_with("2="))
				c = std::stoi(token.substr(2));
		}
		if (c != 64 || w != h)
			continue;
		if (!supported_feature_width(w) || (info.size && info.size != 8 * w))
			throw std::runtime_error("expected 256, 320 or 384 square SEA-RAFT model");
		info.size = 8 * w;
		++planes;
	}
	if (planes != 6 || info.iterations < 1 || info.iterations > 2)
		throw std::runtime_error("expected SEA-RAFT S with six output planes and one or two SeaRaftCorr layers");
	return info;
}

struct network::impl
{
	model_info model;
	ncnn::Net net;
	ncnn::Mat result;
};

network::network(const std::filesystem::path & dir, const device_uuid & uuid) :
        state(std::make_unique<impl>())
{
	state->model = inspect_model(dir);
	auto & net = state->net;
	const int index = device_index(uuid);
	net.register_custom_layer("SeaRaftCorr", [](void *) -> ncnn::Layer * { return new searaft_corr; });
	net.opt.num_threads = 1;
	net.opt.use_vulkan_compute = true;
	net.set_vulkan_device(index);
	net.opt.use_fp16_packed = true;
	net.opt.use_fp16_storage = true;
	net.opt.use_fp16_arithmetic = false;
	net.opt.use_bf16_storage = false;
	net.opt.use_cooperative_matrix = true;
	net.opt.use_packing_layout = true;
	if (net.load_param((dir / "model.ncnn.param").c_str()) != 0 ||
	    net.load_model((dir / "model.ncnn.bin").c_str()) != 0 || !net.opt.use_vulkan_compute)
		throw std::runtime_error("failed to load SEA-RAFT Vulkan model in " + dir.string());
}

network::~network() = default;

std::span<const float> network::infer(std::span<const float> current, std::span<const float> previous)
{
	const int size = state->model.size;
	const size_t pixels = state->model.pixels();
	if (current.size() != 3 * pixels || previous.size() != 3 * pixels)
		throw std::invalid_argument("RGB input size does not match the SEA-RAFT model");
	auto ex = state->net.create_extractor();
	auto & out = state->result;
	if (ex.input("in0", ncnn::Mat(size, size, 3, const_cast<float *>(current.data()))) ||
	    ex.input("in1", ncnn::Mat(size, size, 3, const_cast<float *>(previous.data()))) ||
	    ex.extract("out0", out) || out.w != size || out.h != size || out.c != 6 ||
	    out.elempack != 1 || out.elemsize != 4 || out.cstep != pixels)
		throw std::runtime_error("invalid SEA-RAFT inference or output shape");
	return {static_cast<const float *>(out.data), 6 * pixels};
}
} // namespace wivrn::flow
