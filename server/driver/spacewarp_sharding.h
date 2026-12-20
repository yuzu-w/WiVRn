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

// Header-only helpers used by wivrn_session to turn an encoded SpaceWarp depth frame
// into to_headset::spacewarp_data_shard packets. Kept free of Vulkan/Monado dependencies
// so they can be unit tested standalone (tests/test_spacewarp_sharding.cpp).

#include "wivrn_packets.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <utility>

namespace wivrn
{

struct spacewarp_dims
{
	uint16_t width;
	uint16_t height;
};

// Bounds applied to the headset-recommended XR_FB_space_warp image size before it is
// handed to compositor::configure_spacewarp_depth() (which further caps to
// WIVRN_SPACEWARP_MAX_DEPTH_DIM, default 384).
inline constexpr uint16_t spacewarp_session_min_dim = 64;
inline constexpr uint16_t spacewarp_session_max_dim = spacewarp_max_depth_dim; // 1024

// Validates and clamps the headset recommended size: even, within [64, 1024].
// Returns nullopt for unusable (zero) dimensions.
inline std::optional<spacewarp_dims> spacewarp_clamp_dims(uint16_t width, uint16_t height) noexcept
{
	if (width == 0 or height == 0)
		return std::nullopt;

	auto clamp = [](uint16_t v) {
		v = std::clamp(v, spacewarp_session_min_dim, spacewarp_session_max_dim);
		return static_cast<uint16_t>(v & ~uint16_t(1));
	};
	return spacewarp_dims{clamp(width), clamp(height)};
}

// Number of shards needed for a compressed payload, 0 if it does not fit in max_shards.
// An empty payload still needs one (header-only) shard.
inline constexpr size_t spacewarp_shard_count(size_t payload_size, size_t max_payload_size) noexcept
{
	if (max_payload_size == 0)
		return 0;
	if (payload_size == 0)
		return 1;
	const size_t n = (payload_size + max_payload_size - 1) / max_payload_size;
	return n > to_headset::spacewarp_data_shard::max_shards ? 0 : n;
}

// Splits an encoded depth frame into spacewarp_data_shard packets and calls send(shard&&) for each.
// Frame is any type with the fields of wivrn::encoded_depth_frame (server/compositor/depth_capture.h).
//
// - Discontinuity-only frames (discontinuity flag + empty payload) produce exactly one shard:
//   shard_idx = 0, total_shards = 1, header->uncompressed_size = 0, payload = {}.
// - Normal frames are split into chunks of at most max_payload_size bytes; shard 0 carries the header.
//   Use max_payload_size = spacewarp_data_shard::max_payload_size on UDP, or a large value
//   (single shard) when the stream is TCP only.
//
// Returns the number of shards emitted, 0 if the frame was rejected (empty non-discontinuity
// payload, oversized payload).
template <typename Frame, typename Send>
size_t spacewarp_emit_shards(const Frame & f, size_t max_payload_size, Send && send)
{
	using shard_t = to_headset::spacewarp_data_shard;

	const bool discontinuity_only = (f.flags & spacewarp_flag_discontinuity) and f.compressed_payload.empty();

	shard_t::header_t header{
	        .width = f.width,
	        .height = f.height,
	        .near_z = f.near_z,
	        .far_z = f.far_z,
	        .uncompressed_size = f.uncompressed_size,
	        .depth_format = f.depth_format,
	        .compression = f.compression,
	        .precision_bits = f.precision_bits,
	        .flags = f.flags,
	};

	if (discontinuity_only)
	{
		header.uncompressed_size = 0;
		send(shard_t{
		        .frame_idx = f.frame_idx,
		        .shard_idx = 0,
		        .total_shards = 1,
		        .header = header,
		        .payload = {},
		        .data = {},
		});
		return 1;
	}

	if (f.compressed_payload.empty() or f.uncompressed_size == 0)
		return 0;

	// UDP::send_raw / TCP::send_raw encrypt the referenced spans in place (as for video shards):
	// the sink buffer is per-frame scratch memory owned by the depth sender thread and each byte
	// belongs to exactly one shard, so it is safe to hand out a mutable view.
	std::span<uint8_t> payload{const_cast<uint8_t *>(f.compressed_payload.data()), f.compressed_payload.size()};

	// Keep each shard below the 0x7fff'ffff span size limit even in TCP mode
	max_payload_size = std::min<size_t>(max_payload_size, 0x7fff'0000);

	const size_t total = spacewarp_shard_count(payload.size(), max_payload_size);
	if (total == 0)
		return 0;

	for (size_t i = 0; i < total; ++i)
	{
		const size_t offset = i * max_payload_size;
		const size_t size = std::min(max_payload_size, payload.size() - offset);
		send(shard_t{
		        .frame_idx = f.frame_idx,
		        .shard_idx = static_cast<uint16_t>(i),
		        .total_shards = static_cast<uint16_t>(total),
		        .header = i == 0 ? std::optional(header) : std::nullopt,
		        .payload = payload.subspan(offset, size),
		        .data = {},
		});
	}
	return total;
}

// Stage 4b.2: one compressed residual motion frame (server/compositor/flow_residual.h)
struct encoded_flow_frame
{
	uint64_t frame_idx = 0;
	to_headset::spacewarp_flow_shard::header_t header{};
	std::span<uint8_t> compressed_payload; // per-frame scratch, encrypted in place by send_raw
};

// Splits a residual motion frame into spacewarp_flow_shard packets. Returns the number of shards
// emitted, 0 if the payload is empty or does not fit in max_shards.
template <typename Send>
size_t spacewarp_emit_flow_shards(const encoded_flow_frame & f, size_t max_payload_size, Send && send)
{
	using shard_t = to_headset::spacewarp_flow_shard;
	if (f.compressed_payload.empty() or max_payload_size == 0)
		return 0;
	max_payload_size = std::min<size_t>(max_payload_size, 0x7fff'0000);
	const size_t total = (f.compressed_payload.size() + max_payload_size - 1) / max_payload_size;
	if (total > shard_t::max_shards)
		return 0;
	for (size_t i = 0; i < total; ++i)
	{
		const size_t offset = i * max_payload_size;
		const size_t size = std::min(max_payload_size, f.compressed_payload.size() - offset);
		send(shard_t{
		        .frame_idx = f.frame_idx,
		        .shard_idx = static_cast<uint16_t>(i),
		        .total_shards = static_cast<uint16_t>(total),
		        .header = i == 0 ? std::optional(f.header) : std::nullopt,
		        .payload = f.compressed_payload.subspan(offset, size),
		        .data = {},
		});
	}
	return total;
}

} // namespace wivrn
