// SPDX-License-Identifier: GPL-3.0-or-later
#include "../server/compositor/flow_ncnn.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <vector>
#include <vulkan/vulkan.h>

namespace flow = wivrn::flow;
static std::vector<float> read_file(const std::filesystem::path & path, size_t count)
{
	std::vector<float> data(count);
	std::ifstream f(path, std::ios::binary);
	if (!f.read(reinterpret_cast<char *>(data.data()), std::streamsize(count * sizeof(float))) || f.peek() != EOF)
		throw std::runtime_error("invalid file " + path.string());
	return data;
}

int main(int argc, char ** argv)
try
{
	if (argc < 2 || argc > 3)
		throw std::runtime_error("usage: test-flow-ncnn MODEL_DIR [device name substring]");
	const std::filesystem::path dir(argv[1]);
	const auto model = flow::inspect_model(dir);
	const int pixels = model.pixels();
	auto a = read_file(dir / "in0.bin", 3 * pixels);
	auto b = read_file(dir / "in1.bin", 3 * pixels);
	auto ref = read_file(dir / "ref.bin", 6 * pixels);
	VkApplicationInfo app{};
	app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
	app.apiVersion = VK_API_VERSION_1_1;
	VkInstanceCreateInfo ci{};
	ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
	ci.pApplicationInfo = &app;
	VkInstance instance;
	if (vkCreateInstance(&ci, nullptr, &instance) != VK_SUCCESS)
		throw std::runtime_error("vkCreateInstance failed");
	uint32_t count = 0;
	vkEnumeratePhysicalDevices(instance, &count, nullptr);
	std::vector<VkPhysicalDevice> devices(count);
	vkEnumeratePhysicalDevices(instance, &count, devices.data());
	flow::device_uuid uuid{};
	bool found = false;
	for (auto device: devices)
	{
		VkPhysicalDeviceIDProperties id{};
		id.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
		VkPhysicalDeviceProperties2 p{};
		p.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
		p.pNext = &id;
		vkGetPhysicalDeviceProperties2(device, &p);
		if (argc == 3 ? std::string_view(p.properties.deviceName).contains(argv[2]) : p.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)
		{
			std::printf("testing %s\n", p.properties.deviceName);
			std::ranges::copy(id.deviceUUID, uuid.begin());
			found = true;
			break;
		}
	}
	vkDestroyInstance(instance, nullptr);
	if (!found)
		throw std::runtime_error("no matching Vulkan device");
	flow::network net(dir, uuid);
	for (int i = 0; i < 3; ++i)
	{
		auto start = std::chrono::steady_clock::now();
		auto result = net.infer(a, b);
		double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
		double epe = 0, info = 0;
		for (int j = 0; j < pixels; ++j)
		{
			epe += std::hypot(result[j] - ref[j], result[j + pixels] - ref[j + pixels]);
			for (int c = 2; c < 6; ++c)
				info += std::abs(result[j + c * pixels] - ref[j + c * pixels]);
		}
		epe /= pixels;
		info /= 4 * pixels;
		std::printf("run %d, %.2f ms, EPE %.6f, info MAE %.6f\n", i, ms, epe, info);
		if (!(epe < 0.03 && info < 0.05))
			return 1;
	}
	return 0;
}
catch (const std::exception & e)
{
	std::fprintf(stderr, "%s\n", e.what());
	return 1;
}
