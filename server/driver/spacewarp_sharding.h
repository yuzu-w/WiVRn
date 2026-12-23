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

// Wire size of spacewarp_data_shard::header_t as produced by wivrn_serialization.h
inline size_t spacewarp_header_wire_size(const to_headset::spacewarp_data_shard::header_t & h) noexcept
{
	// Base fields: width(2) + height(2) + near_z(8) + far_z(8) + uncompressed_size(4)
	// + depth_format(1) + compression(1) + precision_bits(1) + flags(1) = 28 bytes
	size_t sz = 28;
	// app_delta: 1 byte optional tag + 8 (prev_frame_idx) + 28 (XrPosef)
	sz += 1 + (h.app_delta ? 36 : 0);
	// hands[2]: 2 x (1 byte optional tag + 28 XrPosef)
	for (const auto & hand: h.hands)
		sz += 1 + (hand ? 28 : 0);
	// overlays: 2 bytes vector length (< 0x7fff) + 42 bytes per overlay_t (1 kind + 1 flags + 28 pose + 12 params)
	sz += 2 + h.overlays.size() * 42;
	// residual_mv: 1 byte optional tag + 32 bytes (2 width + 2 height + 16 bbox + 4 max_abs_ndc + 4 comp + 4 uncomp)
	sz += 1 + (h.residual_mv ? 32 : 0);
	return sz;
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

// Shard count when shard 0 has a smaller payload cap than subsequent shards (due to variable header_t).
inline constexpr size_t spacewarp_shard_count(size_t payload_size, size_t shard0_max_payload, size_t tail_max_payload) noexcept
{
	if (tail_max_payload == 0)
		return 0;
	if (payload_size == 0)
		return 1;
	if (payload_size <= shard0_max_payload)
		return 1;
	const size_t rem = payload_size - shard0_max_payload;
	const size_t n = 1 + (rem + tail_max_payload - 1) / tail_max_payload;
	return n > to_headset::spacewarp_data_shard::max_shards ? 0 : n;
}

// Splits an encoded depth frame into spacewarp_data_shard packets and calls send(shard&&) for each.
// Frame is any type with the fields of wivrn::encoded_depth_frame (server/compositor/depth_capture.h).
//
// - Discontinuity-only frames (discontinuity flag + empty payload) produce exactly one shard:
//   shard_idx = 0, total_shards = 1, header->uncompressed_size = 0, payload = {}.
// - Normal frames are split into chunks of at most max_payload_size bytes; shard 0 carries the header
//   and shrinks its payload slice when needed to keep the encrypted UDP datagram <= 1412 bytes.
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
	        .app_delta = f.app_delta,
	};
	if constexpr (requires { f.hands; })
		header.hands = f.hands;
	if constexpr (requires { f.overlays; })
	{
		const size_t count = std::min(f.overlays.size(), shard_t::max_overlays);
		header.overlays.assign(f.overlays.begin(), f.overlays.begin() + static_cast<std::ptrdiff_t>(count));
	}
	if constexpr (requires { f.residual_mv; })
		header.residual_mv = f.residual_mv;

	if (discontinuity_only)
	{
		header.uncompressed_size = 0;
		header.app_delta.reset();
		header.hands = {};
		header.overlays.clear();
		header.residual_mv.reset();
		send(shard_t{
		        .frame_idx = f.frame_idx,
		        .shard_idx = 0,
		        .total_shards = 1,
		        .header = std::move(header),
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

	// On UDP (max_payload_size <= max_udp_datagram_size), keep shard 0's encrypted datagram <= 1412 bytes.
	// Shard 0 envelope overhead: 8 (IV) + 1 (variant) + 8 (frame) + 2 (shard) + 2 (total) + 1 (header opt) + 2 (payload span len) = 24 bytes.
	size_t shard0_max_payload = max_payload_size;
	if (max_payload_size <= shard_t::max_udp_datagram_size)
	{
		constexpr size_t shard0_envelope = 24;
		const size_t header_bytes = spacewarp_header_wire_size(header);
		if (shard0_envelope + header_bytes >= shard_t::max_udp_datagram_size)
			shard0_max_payload = 0;
		else
			shard0_max_payload = std::min(max_payload_size, shard_t::max_udp_datagram_size - shard0_envelope - header_bytes);
	}

	const size_t total = spacewarp_shard_count(payload.size(), shard0_max_payload, max_payload_size);
	if (total == 0)
		return 0;

	size_t offset = 0;
	for (size_t i = 0; i < total; ++i)
	{
		const size_t cap = (i == 0) ? shard0_max_payload : max_payload_size;
		const size_t size = std::min(cap, payload.size() - offset);
		send(shard_t{
		        .frame_idx = f.frame_idx,
		        .shard_idx = static_cast<uint16_t>(i),
		        .total_shards = static_cast<uint16_t>(total),
		        .header = i == 0 ? std::optional(std::move(header)) : std::nullopt,
		        .payload = payload.subspan(offset, size),
		        .data = {},
		});
		offset += size;
	}
	return total;
}

// Stage 2B: one compressed residual optical flow frame (server/compositor/flow_sender.h)
struct encoded_flow_frame
{
	uint64_t frame_idx = 0;
	to_headset::spacewarp_flow_shard::header_t header{};
	std::span<uint8_t> compressed_payload; // per-frame scratch, encrypted in place by send_raw
};

// Splits a residual motion frame into spacewarp_flow_shard packets. Returns the number of shards
// emitted, 0 if the header/payload is invalid or does not fit in max_shards.
template <typename Send>
size_t spacewarp_emit_flow_shards(const encoded_flow_frame & f, size_t max_payload_size, Send && send)
{
	using shard_t = to_headset::spacewarp_flow_shard;
	if (f.compressed_payload.empty() or max_payload_size == 0 or
	    f.header.width == 0 or f.header.height == 0 or
	    f.header.width > shard_t::max_dim or f.header.height > shard_t::max_dim)
		return 0;
	const uint64_t expected_bytes = uint64_t(f.header.width) * f.header.height * 4u;
	if (expected_bytes > shard_t::max_uncompressed_size or f.header.uncompressed_size != uint32_t(expected_bytes))
		return 0;

	max_payload_size = std::min<size_t>(max_payload_size, 0x7fff'0000);
	// Shard 0 envelope (24 B) + header_t (30 B) = 54 B overhead.
	constexpr size_t shard0_overhead = 24 + 30;
	size_t shard0_max = max_payload_size;
	if (max_payload_size <= shard_t::max_udp_datagram_size)
	{
		if (shard0_overhead >= shard_t::max_udp_datagram_size)
			return 0;
		shard0_max = std::min(max_payload_size, shard_t::max_udp_datagram_size - shard0_overhead);
	}
	const size_t total = spacewarp_shard_count(f.compressed_payload.size(), shard0_max, max_payload_size);
	if (total == 0 or total > shard_t::max_shards)
		return 0;

	size_t offset = 0;
	for (size_t i = 0; i < total; ++i)
	{
		const size_t cap = (i == 0) ? shard0_max : max_payload_size;
		const size_t size = std::min(cap, f.compressed_payload.size() - offset);
		send(shard_t{
		        .frame_idx = f.frame_idx,
		        .shard_idx = static_cast<uint16_t>(i),
		        .total_shards = static_cast<uint16_t>(total),
		        .header = i == 0 ? std::optional(f.header) : std::nullopt,
		        .payload = f.compressed_payload.subspan(offset, size),
		        .data = {},
		});
		offset += size;
	}
	return total;
}

} // namespace wivrn
