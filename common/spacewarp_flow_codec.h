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

// Stage 2B residual motion codec.
//
// Payload layout (uncompressed): int8 [eye 0..1][row][col][x, y], i.e. directly uploadable as a
// 2-layer VK_FORMAT_R8G8_SNORM image. A value q means a residual motion of q * ndc_step[axis]
// in the headset MV convention (cur_ndc - prev_ndc, Vulkan NDC, y down). Valid values are
// [-127, 127].

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace wivrn
{

inline constexpr size_t spacewarp_flow_max_uncompressed_size = 512u * 512u * 2u * 2u; // 1 MiB

enum class spacewarp_flow_compression : uint8_t
{
	none = 0,
	deflate = 1,       // raw deflate, level 1
	delta_deflate = 2, // delta of each component along the stream (x, y interleaved, stride 2), then raw deflate
};

class spacewarp_flow_codec
{
public:
	spacewarp_flow_codec();
	~spacewarp_flow_codec();
	spacewarp_flow_codec(const spacewarp_flow_codec &) = delete;
	spacewarp_flow_codec & operator=(const spacewarp_flow_codec &) = delete;

	// Compresses raw into out. Returns false on failure.
	bool encode(std::span<const int8_t> raw, spacewarp_flow_compression compression, std::vector<uint8_t> & out);

	// Decompresses into out (resized to expected_size). Returns false if the payload is invalid,
	// exceeds spacewarp_flow_max_uncompressed_size, has trailing garbage, or does not decompress
	// to exactly expected_size bytes.
	bool decode(std::span<const uint8_t> compressed,
	            spacewarp_flow_compression compression,
	            size_t expected_size,
	            std::vector<int8_t> & out);

private:
	bool encode_deflate(std::span<const int8_t> raw, std::vector<uint8_t> & out);
	struct impl;
	std::unique_ptr<impl> state;
};

} // namespace wivrn
