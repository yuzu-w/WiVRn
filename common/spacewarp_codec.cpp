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

#include "spacewarp_codec.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <zlib.h>

#ifdef WIVRN_HAVE_LZ4
#include <lz4.h>
#endif

static_assert(std::endian::native == std::endian::little, "spacewarp_codec assumes little-endian host");

namespace wivrn
{

struct spacewarp_codec_context::impl
{
	std::vector<uint8_t> filtered_buf;
	std::vector<uint16_t> prev_row_q;

	z_stream deflate_stream{};
	bool deflate_initialized = false;

	z_stream inflate_stream{};
	bool inflate_initialized = false;

	~impl()
	{
		if (deflate_initialized)
			deflateEnd(&deflate_stream);
		if (inflate_initialized)
			inflateEnd(&inflate_stream);
	}

	bool ensure_deflate()
	{
		if (not deflate_initialized)
		{
			// Raw deflate (-MAX_WBITS = -15): omits zlib header & Adler-32 checksum for lower CPU latency.
			if (deflateInit2(&deflate_stream, Z_BEST_SPEED, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK)
				return false;
			deflate_initialized = true;
		}
		return deflateReset(&deflate_stream) == Z_OK;
	}

	bool ensure_inflate()
	{
		if (not inflate_initialized)
		{
			if (inflateInit2(&inflate_stream, -MAX_WBITS) != Z_OK)
				return false;
			inflate_initialized = true;
		}
		return inflateReset(&inflate_stream) == Z_OK;
	}
};

spacewarp_codec_context::spacewarp_codec_context() :
        state(std::make_unique<impl>())
{}

spacewarp_codec_context::~spacewarp_codec_context() = default;
spacewarp_codec_context::spacewarp_codec_context(spacewarp_codec_context &&) noexcept = default;
spacewarp_codec_context & spacewarp_codec_context::operator=(spacewarp_codec_context &&) noexcept = default;

bool spacewarp_compression_supported(spacewarp_compression compression) noexcept
{
	switch (compression)
	{
		case spacewarp_compression::none:
		case spacewarp_compression::zlib_med_bs:
			return true;
		case spacewarp_compression::lz4_med_bs:
#ifdef WIVRN_HAVE_LZ4
			return true;
#else
			return false;
#endif
	}
	return false;
}

spacewarp_compression spacewarp_default_compression() noexcept
{
#ifdef WIVRN_HAVE_LZ4
	return spacewarp_compression::lz4_med_bs;
#else
	return spacewarp_compression::zlib_med_bs;
#endif
}

spacewarp_clip_planes normalize_spacewarp_clip_planes(
        const std::array<float, 2> & in_near_z,
        const std::array<float, 2> & in_far_z,
        const std::array<float, 2> & in_min_depth,
        const std::array<float, 2> & in_max_depth) noexcept
{
	spacewarp_clip_planes out{};
	out.valid = true;

	for (size_t v = 0; v < 2; ++v)
	{
		const float nz = in_near_z[v];
		const float fz = in_far_z[v];
		const float dmin = in_min_depth[v];
		const float dmax = in_max_depth[v];

		if (std::isnan(nz) or std::isnan(fz) or std::isnan(dmin) or std::isnan(dmax))
		{
			out.valid = false;
			return out;
		}
		if (nz == fz or dmax <= dmin)
		{
			out.valid = false;
			return out;
		}

		const float raw_near = std::min(nz, fz);
		const float raw_far = std::max(nz, fz);
		if (raw_near <= 0.0f or std::isinf(raw_near))
		{
			out.valid = false;
			return out;
		}

		const bool inf_far = std::isinf(raw_far);
		const float inv_z0 = std::isinf(nz) ? 0.0f : (1.0f / std::max(nz, 1e-4f));
		const float inv_z1 = std::isinf(fz) ? 0.0f : (1.0f / std::max(fz, 1e-4f));

		out.inv_z0[v] = inv_z0;
		out.inv_z1[v] = inv_z1;
		out.reversed_z[v] = inv_z0 < inv_z1;
		out.min_depth[v] = dmin;
		out.inv_depth_span[v] = 1.0f / (dmax - dmin);
		out.near_z[v] = std::clamp(raw_near, 0.01f, 10.0f);
		out.far_z[v] = inf_far ? 1000.0f : std::clamp(raw_far, out.near_z[v] * 2.0f, 10000.0f);
		out.infinite_far |= inf_far;
	}

	return out;
}

uint16_t spacewarp_quantize_depth(
        float z_linear,
        float near_z,
        float far_z,
        spacewarp_depth_format format,
        uint8_t precision_bits) noexcept
{
	if (not std::isfinite(z_linear) or z_linear <= 0.0f or near_z <= 0.0f or far_z <= near_z)
		return 0;

	precision_bits = std::clamp(precision_bits, spacewarp_min_precision_bits, spacewarp_max_precision_bits);
	const uint32_t qmax = (1u << precision_bits) - 1u;
	const float z = std::clamp(z_linear, near_z, far_z);

	float u = 0.0f;
	switch (format)
	{
		case spacewarp_depth_format::d16_log_depth:
			u = std::log2(z / near_z) / std::log2(far_z / near_z);
			break;
		case spacewarp_depth_format::d16_unorm_standard:
			u = (far_z * (z - near_z)) / (z * (far_z - near_z));
			break;
	}
	u = std::clamp(u, 0.0f, 1.0f);
	return static_cast<uint16_t>(std::lround(u * static_cast<float>(qmax)));
}

float spacewarp_dequantize_depth(
        float u_norm,
        float near_z,
        float far_z,
        spacewarp_depth_format format) noexcept
{
	const float u = std::clamp(u_norm, 0.0f, 1.0f);
	switch (format)
	{
		case spacewarp_depth_format::d16_log_depth:
			return near_z * std::exp2(u * std::log2(far_z / near_z));
		case spacewarp_depth_format::d16_unorm_standard: {
			const float inv_near = 1.0f / near_z;
			const float inv_far = 1.0f / far_z;
			const float inv_z = inv_near + u * (inv_far - inv_near);
			return 1.0f / std::max(inv_z, 1e-7f);
		}
	}
	return near_z;
}

namespace
{

inline uint16_t med_predict(uint16_t a, uint16_t b, uint16_t c) noexcept
{
	const uint16_t mn = std::min(a, b);
	const uint16_t mx = std::max(a, b);
	if (c >= mx)
		return mn;
	if (c <= mn)
		return mx;
	return static_cast<uint16_t>(static_cast<int32_t>(a) + static_cast<int32_t>(b) - static_cast<int32_t>(c));
}

inline uint16_t zigzag_encode_u16(uint16_t udiff) noexcept
{
	const uint16_t sign_mask = static_cast<uint16_t>(0u - static_cast<uint32_t>(udiff >> 15));
	return static_cast<uint16_t>((udiff << 1) ^ sign_mask);
}

inline uint16_t zigzag_decode_u16(uint16_t zz) noexcept
{
	const uint16_t inv_mask = static_cast<uint16_t>(0u - static_cast<uint32_t>(zz & 1u));
	return static_cast<uint16_t>((zz >> 1) ^ inv_mask);
}

bool validate_dimensions(uint16_t width, uint16_t height, uint8_t precision_bits) noexcept
{
	return width >= spacewarp_min_depth_dim and width <= spacewarp_max_depth_dim and
	       height >= spacewarp_min_depth_dim and height <= spacewarp_max_depth_dim and
	       precision_bits >= spacewarp_min_precision_bits and precision_bits <= spacewarp_max_precision_bits;
}

void med_zigzag_split_encode(
        std::span<const uint16_t> planar_stereo,
        uint16_t width,
        uint16_t height,
        uint8_t precision_bits,
        std::vector<uint8_t> & out_filtered)
{
	const size_t w = width;
	const size_t h = height;
	const size_t eye_pixels = w * h;
	const size_t total_pixels = eye_pixels * 2;
	out_filtered.resize(total_pixels * 2);

	uint8_t * const hi_plane = out_filtered.data();
	uint8_t * const lo_plane = out_filtered.data() + total_pixels;
	const uint16_t mask = static_cast<uint16_t>((1u << precision_bits) - 1u);

	for (size_t eye = 0; eye < 2; ++eye)
	{
		const uint16_t * const src = planar_stereo.data() + eye * eye_pixels;
		for (size_t y = 0; y < h; ++y)
		{
			const uint16_t * const row_cur = src + y * w;
			const uint16_t * const row_prev = (y > 0) ? (src + (y - 1) * w) : nullptr;
			uint8_t * const hi_row = hi_plane + (y * 2 + eye) * w;
			uint8_t * const lo_row = lo_plane + (y * 2 + eye) * w;

			uint16_t a = 0;
			uint16_t c = 0;
			for (size_t x = 0; x < w; ++x)
			{
				const uint16_t q = static_cast<uint16_t>(row_cur[x] & mask);
				uint16_t pred = 0;
				if (y == 0)
				{
					pred = (x == 0) ? 0u : a;
				}
				else
				{
					const uint16_t b = static_cast<uint16_t>(row_prev[x] & mask);
					pred = (x == 0) ? b : med_predict(a, b, c);
					c = b;
				}

				const uint16_t zz = zigzag_encode_u16(static_cast<uint16_t>(q - pred));
				hi_row[x] = static_cast<uint8_t>(zz >> 8);
				lo_row[x] = static_cast<uint8_t>(zz & 0xFFu);
				a = q;
			}
		}
	}
}

void med_zigzag_split_decode(
        std::span<const uint8_t> filtered,
        uint16_t width,
        uint16_t height,
        uint8_t precision_bits,
        bool expand_to_unorm16,
        std::vector<uint16_t> & prev_row_q,
        std::vector<uint16_t> & out_planar)
{
	const size_t w = width;
	const size_t h = height;
	if (w == 0 or h == 0)
	{
		out_planar.clear();
		return;
	}

	const size_t eye_pixels = w * h;
	const size_t total_pixels = eye_pixels * 2;

	out_planar.resize(total_pixels);
	prev_row_q.resize(w);

	const uint8_t * const hi_plane = filtered.data();
	const uint8_t * const lo_plane = filtered.data() + total_pixels;
	uint16_t * const prev_row = prev_row_q.data();

	const bool do_expand = expand_to_unorm16 and precision_bits < 16;
	const uint32_t mask = (1u << precision_bits) - 1u;
	const uint32_t shl = 16u - precision_bits;
	const uint32_t shr = 2u * precision_bits - 16u;

	auto decode_eye = [&](size_t eye, auto && store_px) {
		uint16_t * const dst = out_planar.data() + eye * eye_pixels;

		// Row 0: pred = 0 at x == 0, else left neighbor a
		{
			const uint8_t * const hi_row = hi_plane + eye * w;
			const uint8_t * const lo_row = lo_plane + eye * w;
			const uint16_t zz0 = static_cast<uint16_t>((static_cast<uint16_t>(hi_row[0]) << 8) | lo_row[0]);
			uint16_t a = zigzag_decode_u16(zz0);
			prev_row[0] = a;
			dst[0] = store_px(a);

			for (size_t x = 1; x < w; ++x)
			{
				const uint16_t zz = static_cast<uint16_t>((static_cast<uint16_t>(hi_row[x]) << 8) | lo_row[x]);
				const uint16_t q = static_cast<uint16_t>(a + zigzag_decode_u16(zz));
				a = q;
				prev_row[x] = q;
				dst[x] = store_px(q);
			}
		}

		// Rows 1..h-1: pred = b at x == 0, else unconditional MED(a, b, c)
		for (size_t y = 1; y < h; ++y)
		{
			const uint8_t * const hi_row = hi_plane + (y * 2 + eye) * w;
			const uint8_t * const lo_row = lo_plane + (y * 2 + eye) * w;
			uint16_t * const dst_row = dst + y * w;

			uint16_t c = prev_row[0];
			const uint16_t zz0 = static_cast<uint16_t>((static_cast<uint16_t>(hi_row[0]) << 8) | lo_row[0]);
			uint16_t a = static_cast<uint16_t>(c + zigzag_decode_u16(zz0));
			prev_row[0] = a;
			dst_row[0] = store_px(a);

			for (size_t x = 1; x < w; ++x)
			{
				const uint16_t b = prev_row[x];
				const uint16_t pred = med_predict(a, b, c);
				const uint16_t zz = static_cast<uint16_t>((static_cast<uint16_t>(hi_row[x]) << 8) | lo_row[x]);
				const uint16_t q = static_cast<uint16_t>(pred + zigzag_decode_u16(zz));
				c = b;
				a = q;
				prev_row[x] = q;
				dst_row[x] = store_px(q);
			}
		}
	};

	if (do_expand)
	{
		auto expand_px = [mask, shl, shr](uint16_t q) noexcept -> uint16_t {
			const uint32_t v = static_cast<uint32_t>(q) & mask;
			return static_cast<uint16_t>((v << shl) | (v >> shr));
		};
		for (size_t eye = 0; eye < 2; ++eye)
			decode_eye(eye, expand_px);
	}
	else
	{
		auto identity_px = [](uint16_t q) noexcept -> uint16_t { return q; };
		for (size_t eye = 0; eye < 2; ++eye)
			decode_eye(eye, identity_px);
	}
}

} // namespace

bool spacewarp_encode_depth(
        spacewarp_codec_context & ctx,
        std::span<const uint16_t> planar_stereo,
        uint16_t width,
        uint16_t height,
        uint8_t precision_bits,
        spacewarp_compression compression,
        std::vector<uint8_t> & out_compressed,
        uint32_t & out_uncompressed_size)
{
	if (not ctx.state or not validate_dimensions(width, height, precision_bits))
		return false;

	const size_t expected_pixels = static_cast<size_t>(width) * height * 2u;
	if (planar_stereo.size() != expected_pixels)
		return false;

	const uint32_t raw_bytes = static_cast<uint32_t>(expected_pixels * sizeof(uint16_t));
	out_uncompressed_size = raw_bytes;

	switch (compression)
	{
		case spacewarp_compression::none: {
			out_compressed.resize(raw_bytes);
			std::memcpy(out_compressed.data(), planar_stereo.data(), raw_bytes);
			return true;
		}

		case spacewarp_compression::zlib_med_bs: {
			auto & s = *ctx.state;
			med_zigzag_split_encode(planar_stereo, width, height, precision_bits, s.filtered_buf);
			if (not s.ensure_deflate())
				return false;

			const uLong bound = deflateBound(&s.deflate_stream, raw_bytes);
			out_compressed.resize(bound);

			s.deflate_stream.next_in = s.filtered_buf.data();
			s.deflate_stream.avail_in = raw_bytes;
			s.deflate_stream.next_out = out_compressed.data();
			s.deflate_stream.avail_out = static_cast<uInt>(out_compressed.size());

			const int ret = deflate(&s.deflate_stream, Z_FINISH);
			if (ret != Z_STREAM_END)
			{
				out_compressed.clear();
				return false;
			}
			out_compressed.resize(s.deflate_stream.total_out);
			return true;
		}

		case spacewarp_compression::lz4_med_bs: {
#ifdef WIVRN_HAVE_LZ4
			auto & s = *ctx.state;
			med_zigzag_split_encode(planar_stereo, width, height, precision_bits, s.filtered_buf);
			const int max_dst = LZ4_compressBound(static_cast<int>(raw_bytes));
			if (max_dst <= 0)
				return false;
			out_compressed.resize(static_cast<size_t>(max_dst));
			const int written = LZ4_compress_fast(
			        reinterpret_cast<const char *>(s.filtered_buf.data()),
			        reinterpret_cast<char *>(out_compressed.data()),
			        static_cast<int>(raw_bytes),
			        max_dst,
			        1);
			if (written <= 0)
			{
				out_compressed.clear();
				return false;
			}
			out_compressed.resize(static_cast<size_t>(written));
			return true;
#else
			return false;
#endif
		}
	}
	return false;
}

bool spacewarp_decode_depth(
        spacewarp_codec_context & ctx,
        std::span<const uint8_t> compressed,
        uint32_t expected_uncompressed_size,
        uint16_t width,
        uint16_t height,
        uint8_t precision_bits,
        spacewarp_compression compression,
        bool expand_to_unorm16,
        std::vector<uint16_t> & out_planar_stereo)
{
	if (not ctx.state or not validate_dimensions(width, height, precision_bits))
		return false;

	const size_t expected_pixels = static_cast<size_t>(width) * height * 2u;
	const uint32_t expected_bytes = static_cast<uint32_t>(expected_pixels * sizeof(uint16_t));
	if (expected_uncompressed_size != expected_bytes)
		return false;

	switch (compression)
	{
		case spacewarp_compression::none: {
			if (compressed.size() != expected_bytes)
				return false;
			out_planar_stereo.resize(expected_pixels);
			std::memcpy(out_planar_stereo.data(), compressed.data(), expected_bytes);
			if (expand_to_unorm16)
			{
				for (uint16_t & q: out_planar_stereo)
					q = spacewarp_expand_to_unorm16(q, precision_bits);
			}
			return true;
		}

		case spacewarp_compression::zlib_med_bs: {
			if (compressed.empty() or compressed.size() > std::numeric_limits<uInt>::max())
				return false;
			auto & s = *ctx.state;
			if (not s.ensure_inflate())
				return false;

			s.filtered_buf.resize(expected_bytes);
			s.inflate_stream.next_in = const_cast<Bytef *>(compressed.data());
			s.inflate_stream.avail_in = static_cast<uInt>(compressed.size());
			s.inflate_stream.next_out = s.filtered_buf.data();
			s.inflate_stream.avail_out = expected_bytes;

			const int ret = inflate(&s.inflate_stream, Z_FINISH);
			if (ret != Z_STREAM_END or s.inflate_stream.total_out != expected_bytes)
				return false;

			med_zigzag_split_decode(
			        s.filtered_buf,
			        width,
			        height,
			        precision_bits,
			        expand_to_unorm16,
			        s.prev_row_q,
			        out_planar_stereo);
			return true;
		}

		case spacewarp_compression::lz4_med_bs: {
#ifdef WIVRN_HAVE_LZ4
			if (compressed.empty() or compressed.size() > static_cast<size_t>(std::numeric_limits<int>::max()))
				return false;
			auto & s = *ctx.state;
			s.filtered_buf.resize(expected_bytes);
			const int decoded = LZ4_decompress_safe(
			        reinterpret_cast<const char *>(compressed.data()),
			        reinterpret_cast<char *>(s.filtered_buf.data()),
			        static_cast<int>(compressed.size()),
			        static_cast<int>(expected_bytes));
			if (decoded != static_cast<int>(expected_bytes))
				return false;

			med_zigzag_split_decode(
			        s.filtered_buf,
			        width,
			        height,
			        precision_bits,
			        expand_to_unorm16,
			        s.prev_row_q,
			        out_planar_stereo);
			return true;
#else
			return false;
#endif
		}
	}
	return false;
}

bool spacewarp_validate_mv_bboxes(
        const std::array<std::array<uint16_t, 4>, 2> & bbox,
        uint16_t width,
        uint16_t height,
        size_t & out_sample_count) noexcept
{
	out_sample_count = 0;
	if (width < spacewarp_min_depth_dim or width > spacewarp_max_depth_dim or
	    height < spacewarp_min_depth_dim or height > spacewarp_max_depth_dim)
		return false;

	size_t total_pixels = 0;
	for (size_t e = 0; e < 2; ++e)
	{
		const uint16_t x0 = bbox[e][0];
		const uint16_t y0 = bbox[e][1];
		const uint16_t x1 = bbox[e][2];
		const uint16_t y1 = bbox[e][3];
		if (x0 == 0 and y0 == 0 and x1 == 0 and y1 == 0)
			continue;
		if (x0 >= x1 or y0 >= y1 or x1 > width or y1 > height)
			return false;
		total_pixels += static_cast<size_t>(x1 - x0) * static_cast<size_t>(y1 - y0);
	}
	out_sample_count = total_pixels * 2u;
	return true;
}

bool spacewarp_encode_residual_mv(
        spacewarp_codec_context & ctx,
        std::span<const int16_t> packed_bbox_mv,
        spacewarp_compression compression,
        std::vector<uint8_t> & out_compressed,
        uint32_t & out_uncompressed_size)
{
	out_compressed.clear();
	out_uncompressed_size = 0;

	// Must contain an even number of int16_t samples (dx, dy pairs) and fit in 2 * max_dim^2 pixels.
	constexpr size_t max_samples = static_cast<size_t>(spacewarp_max_depth_dim) * spacewarp_max_depth_dim * 4u;
	if (not ctx.state or packed_bbox_mv.empty() or (packed_bbox_mv.size() & 1u) != 0u or packed_bbox_mv.size() > max_samples)
		return false;

	const size_t pixel_count = packed_bbox_mv.size() / 2u;
	const uint32_t raw_bytes = static_cast<uint32_t>(packed_bbox_mv.size() * sizeof(int16_t));
	out_uncompressed_size = raw_bytes;

	switch (compression)
	{
		case spacewarp_compression::none: {
			out_compressed.resize(raw_bytes);
			std::memcpy(out_compressed.data(), packed_bbox_mv.data(), raw_bytes);
			return true;
		}

		case spacewarp_compression::zlib_med_bs:
		case spacewarp_compression::lz4_med_bs: {
			auto & s = *ctx.state;
			// Lossless 4-plane byte split: [dx_hi][dx_lo][dy_hi][dy_lo] preserves (0,0) & INT16_MIN bit-exact.
			s.filtered_buf.resize(raw_bytes);
			uint8_t * const dx_hi = s.filtered_buf.data();
			uint8_t * const dx_lo = dx_hi + pixel_count;
			uint8_t * const dy_hi = dx_lo + pixel_count;
			uint8_t * const dy_lo = dy_hi + pixel_count;

			for (size_t i = 0; i < pixel_count; ++i)
			{
				const uint16_t ux = static_cast<uint16_t>(packed_bbox_mv[i * 2u]);
				const uint16_t uy = static_cast<uint16_t>(packed_bbox_mv[i * 2u + 1u]);
				dx_hi[i] = static_cast<uint8_t>(ux >> 8);
				dx_lo[i] = static_cast<uint8_t>(ux & 0xFFu);
				dy_hi[i] = static_cast<uint8_t>(uy >> 8);
				dy_lo[i] = static_cast<uint8_t>(uy & 0xFFu);
			}

			if (compression == spacewarp_compression::zlib_med_bs)
			{
				if (not s.ensure_deflate())
					return false;
				const uLong bound = deflateBound(&s.deflate_stream, raw_bytes);
				out_compressed.resize(bound);

				s.deflate_stream.next_in = s.filtered_buf.data();
				s.deflate_stream.avail_in = raw_bytes;
				s.deflate_stream.next_out = out_compressed.data();
				s.deflate_stream.avail_out = static_cast<uInt>(out_compressed.size());

				const int ret = deflate(&s.deflate_stream, Z_FINISH);
				if (ret != Z_STREAM_END)
				{
					out_compressed.clear();
					return false;
				}
				out_compressed.resize(s.deflate_stream.total_out);
				return true;
			}
			else
			{
#ifdef WIVRN_HAVE_LZ4
				const int max_dst = LZ4_compressBound(static_cast<int>(raw_bytes));
				if (max_dst <= 0)
					return false;
				out_compressed.resize(static_cast<size_t>(max_dst));
				const int written = LZ4_compress_fast(
				        reinterpret_cast<const char *>(s.filtered_buf.data()),
				        reinterpret_cast<char *>(out_compressed.data()),
				        static_cast<int>(raw_bytes),
				        max_dst,
				        1);
				if (written <= 0)
				{
					out_compressed.clear();
					return false;
				}
				out_compressed.resize(static_cast<size_t>(written));
				return true;
#else
				return false;
#endif
			}
		}
	}
	return false;
}

bool spacewarp_decode_residual_mv(
        spacewarp_codec_context & ctx,
        std::span<const uint8_t> compressed,
        uint32_t expected_uncompressed_size,
        spacewarp_compression compression,
        std::vector<int16_t> & out_packed_bbox_mv)
{
	constexpr uint32_t max_bytes = static_cast<uint32_t>(spacewarp_max_depth_dim) * spacewarp_max_depth_dim * 8u;
	if (not ctx.state or expected_uncompressed_size == 0 or (expected_uncompressed_size & 3u) != 0u or
	    expected_uncompressed_size > max_bytes)
		return false;

	const size_t sample_count = expected_uncompressed_size / sizeof(int16_t);
	const size_t pixel_count = sample_count / 2u;

	switch (compression)
	{
		case spacewarp_compression::none: {
			if (compressed.size() != expected_uncompressed_size)
				return false;
			out_packed_bbox_mv.resize(sample_count);
			std::memcpy(out_packed_bbox_mv.data(), compressed.data(), expected_uncompressed_size);
			return true;
		}

		case spacewarp_compression::zlib_med_bs:
		case spacewarp_compression::lz4_med_bs: {
			if (compressed.empty() or compressed.size() > std::numeric_limits<uInt>::max())
				return false;
			auto & s = *ctx.state;
			s.filtered_buf.resize(expected_uncompressed_size);

			if (compression == spacewarp_compression::zlib_med_bs)
			{
				if (not s.ensure_inflate())
					return false;
				s.inflate_stream.next_in = const_cast<Bytef *>(compressed.data());
				s.inflate_stream.avail_in = static_cast<uInt>(compressed.size());
				s.inflate_stream.next_out = s.filtered_buf.data();
				s.inflate_stream.avail_out = expected_uncompressed_size;
				const int ret = inflate(&s.inflate_stream, Z_FINISH);
				if (ret != Z_STREAM_END or s.inflate_stream.total_out != expected_uncompressed_size)
					return false;
			}
			else
			{
#ifdef WIVRN_HAVE_LZ4
				const int decoded = LZ4_decompress_safe(
				        reinterpret_cast<const char *>(compressed.data()),
				        reinterpret_cast<char *>(s.filtered_buf.data()),
				        static_cast<int>(compressed.size()),
				        static_cast<int>(expected_uncompressed_size));
				if (decoded != static_cast<int>(expected_uncompressed_size))
					return false;
#else
				return false;
#endif
			}

			out_packed_bbox_mv.resize(sample_count);
			const uint8_t * const dx_hi = s.filtered_buf.data();
			const uint8_t * const dx_lo = dx_hi + pixel_count;
			const uint8_t * const dy_hi = dx_lo + pixel_count;
			const uint8_t * const dy_lo = dy_hi + pixel_count;
			for (size_t i = 0; i < pixel_count; ++i)
			{
				const uint16_t ux = static_cast<uint16_t>((static_cast<uint16_t>(dx_hi[i]) << 8) | dx_lo[i]);
				const uint16_t uy = static_cast<uint16_t>((static_cast<uint16_t>(dy_hi[i]) << 8) | dy_lo[i]);
				out_packed_bbox_mv[i * 2u] = static_cast<int16_t>(ux);
				out_packed_bbox_mv[i * 2u + 1u] = static_cast<int16_t>(uy);
			}
			return true;
		}
	}
	return false;
}

} // namespace wivrn
