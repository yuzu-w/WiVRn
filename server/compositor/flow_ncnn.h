// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>

namespace wivrn::flow
{
struct model_info
{
	int size = 0;
	int iterations = 0;
	int pixels() const
	{
		return size * size;
	}
};
model_info inspect_model(const std::filesystem::path & directory);
using device_uuid = std::array<uint8_t, 16>;

// Keep ncnn's private Vulkan headers out of the compositor.
class network
{
	struct impl;
	std::unique_ptr<impl> state;

public:
	network(const std::filesystem::path & directory, const device_uuid & uuid);
	~network();

	// CHW RGB floats (0..255). Output planes are backward dx,dy in pixels,
	// two mixture logits and two log scales, valid until the next inference.
	std::span<const float> infer(std::span<const float> current, std::span<const float> previous);
};
} // namespace wivrn::flow
