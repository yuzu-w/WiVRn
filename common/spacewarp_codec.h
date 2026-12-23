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

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace wivrn
{

enum class spacewarp_depth_format : uint8_t
{
	// Standard forward-Z perspective depth in [0, 1] quantized to precision_bits (0 = near_z, max = far_z)
	d16_unorm_standard = 0,
	// Log-encoded linear view-space depth in [0, 1]: u = log2(z / near_z) / log2(far_z / near_z)
	d16_log_depth = 1,
};

enum class spacewarp_compression : uint8_t
{
	none = 0,        // Raw little-endian planar uint16_t [Eye0][Eye1]
	lz4_med_bs = 1,  // MED 2D predictor + ZigZag + Hi/Lo SBS byte-plane split + LZ4 block (optional drop-in)
	zlib_med_bs = 2, // MED 2D predictor + ZigZag + Hi/Lo SBS byte-plane split + raw deflate level 1 (ZLIB::ZLIB)
};

enum spacewarp_flags : uint8_t
{
	spacewarp_flag_discontinuity = 1u << 0,
	spacewarp_flag_has_mv = 1u << 1,
	spacewarp_flag_external_src = 1u << 2,
	spacewarp_flag_infinite_far = 1u << 3,
	spacewarp_flag_mv_absolute = 1u << 4, // replace XY instead of adding to static MV
};

inline constexpr uint8_t spacewarp_mv_flags = spacewarp_flag_has_mv | spacewarp_flag_mv_absolute;

struct spacewarp_clip_planes
{
	std::array<float, 2> near_z{};      // Clean positive finite near clip (meters)
	std::array<float, 2> far_z{};       // Clean positive finite far clip (meters, > near_z)
	std::array<float, 2> inv_z0{};      // 1 / raw_near_z (0 if infinite)
	std::array<float, 2> inv_z1{};      // 1 / raw_far_z  (0 if infinite)
	std::array<float, 2> min_depth{};   // Unmap depth range start
	std::array<float, 2> inv_depth_span{}; // 1 / (max_depth - min_depth)
	std::array<bool, 2> reversed_z{};   // True when raw near_z > raw far_z
	bool infinite_far = false;
	bool valid = false;
};

// Reusable codec scratch & compressor state so steady-state encode/decode performs zero allocations.
// Not thread-safe across concurrent calls on the same instance (use one per worker thread).
class spacewarp_codec_context
{
public:
	spacewarp_codec_context();
	~spacewarp_codec_context();
	spacewarp_codec_context(spacewarp_codec_context &&) noexcept;
	spacewarp_codec_context & operator=(spacewarp_codec_context &&) noexcept;
	spacewarp_codec_context(const spacewarp_codec_context &) = delete;
	spacewarp_codec_context & operator=(const spacewarp_codec_context &) = delete;

	struct impl;
	std::unique_ptr<impl> state;
};

inline constexpr uint16_t spacewarp_min_depth_dim = 16;
inline constexpr uint16_t spacewarp_max_depth_dim = 1024;
inline constexpr uint8_t spacewarp_min_precision_bits = 10;
inline constexpr uint8_t spacewarp_max_precision_bits = 16;
inline constexpr uint8_t spacewarp_default_precision_bits = 12;

// Sentinel value in quantized int16_t avatar MV (both modes):
//   (0, 0)                     -> static / non-avatar pixel (keep static MV + allow hand ellipsoid)
//   (INT16_MIN, INT16_MIN)     -> valid avatar pixel with zero vector (suppresses hand ellipsoid)
//   any other (qx, qy)         -> valid avatar pixel, mv_ndc = (qx, qy) * (max_abs_ndc / 32767.0f)
inline constexpr int16_t spacewarp_mv_zero_avatar_sentinel = -32768;

// Computes the total number of int16_t samples (2 per pixel: dx, dy) covered by per-eye half-open
// bounding boxes [x0, y0, x1, y1). Returns false if any non-empty bbox exceeds [width, height].
bool spacewarp_validate_mv_bboxes(
        const std::array<std::array<uint16_t, 4>, 2> & bbox,
        uint16_t width,
        uint16_t height,
        size_t & out_sample_count) noexcept;

// Returns whether the given compression backend is compiled into this binary.
bool spacewarp_compression_supported(spacewarp_compression compression) noexcept;

// Returns the preferred compiled-in compression backend (lz4_med_bs if built with LZ4, else zlib_med_bs).
spacewarp_compression spacewarp_default_compression() noexcept;

// Normalizes OpenXR per-eye depth parameters (standard/reversed-Z, finite/infinite farZ, min/max depth).
// Sets valid = false on NaN, degenerate near == far, non-positive near, or invalid depth range.
spacewarp_clip_planes normalize_spacewarp_clip_planes(
        const std::array<float, 2> & in_near_z,
        const std::array<float, 2> & in_far_z,
        const std::array<float, 2> & in_min_depth = {0.0f, 0.0f},
        const std::array<float, 2> & in_max_depth = {1.0f, 1.0f}) noexcept;

// Expands a precision_bits value [0 .. (1 << precision_bits) - 1] to full 16-bit UNORM [0 .. 65535].
inline constexpr uint16_t spacewarp_expand_to_unorm16(uint16_t q, uint8_t precision_bits) noexcept
{
	if (precision_bits >= 16)
		return q;
	if (precision_bits < 8)
		return 0;
	const uint32_t mask = (1u << precision_bits) - 1u;
	const uint32_t v = static_cast<uint32_t>(q) & mask;
	return static_cast<uint16_t>((v << (16u - precision_bits)) | (v >> (2u * precision_bits - 16u)));
}

// Quantizes a positive linear view-space depth (meters) into a precision_bits code [0 .. (1<<B)-1].
uint16_t spacewarp_quantize_depth(
        float z_linear,
        float near_z,
        float far_z,
        spacewarp_depth_format format,
        uint8_t precision_bits) noexcept;

// Reconstructs positive linear view-space depth (meters) from a normalized [0, 1] depth value.
float spacewarp_dequantize_depth(
        float u_norm,
        float near_z,
        float far_z,
        spacewarp_depth_format format) noexcept;

// Encodes planar stereo quantized depth (Eye 0 [0..W*H), Eye 1 [W*H..2*W*H)) into out_compressed.
// On success, returns true and sets out_uncompressed_size = 4 * W * H.
bool spacewarp_encode_depth(
        spacewarp_codec_context & ctx,
        std::span<const uint16_t> planar_stereo,
        uint16_t width,
        uint16_t height,
        uint8_t precision_bits,
        spacewarp_compression compression,
        std::vector<uint8_t> & out_compressed,
        uint32_t & out_uncompressed_size);

// Decodes compressed stereo depth into out_planar_stereo (size resized to 2 * W * H).
// If expand_to_unorm16 is true, outputs full-range [0..65535] R16_UNORM values ready for Vulkan upload;
// if false, outputs exact precision_bits codes [0..(1<<B)-1] for bit-exact round-trip verification.
bool spacewarp_decode_depth(
        spacewarp_codec_context & ctx,
        std::span<const uint8_t> compressed,
        uint32_t expected_uncompressed_size,
        uint16_t width,
        uint16_t height,
        uint8_t precision_bits,
        spacewarp_compression compression,
        bool expand_to_unorm16,
        std::vector<uint16_t> & out_planar_stereo);

// Encodes packed per-eye-bbox residual NDC motion vectors (interleaved int16_t dx, dy)
// using lossless 4-byte-plane split + raw deflate/LZ4 (preserves sentinel values bit-exact).
bool spacewarp_encode_residual_mv(
        spacewarp_codec_context & ctx,
        std::span<const int16_t> packed_bbox_mv,
        spacewarp_compression compression,
        std::vector<uint8_t> & out_compressed,
        uint32_t & out_uncompressed_size);

// Decodes packed per-eye-bbox residual NDC motion vectors into out_packed_bbox_mv.
bool spacewarp_decode_residual_mv(
        spacewarp_codec_context & ctx,
        std::span<const uint8_t> compressed,
        uint32_t expected_uncompressed_size,
        spacewarp_compression compression,
        std::vector<int16_t> & out_packed_bbox_mv);

} // namespace wivrn
