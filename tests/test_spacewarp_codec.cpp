/*
 * WiVRn VR streaming - SpaceWarp Depth Codec Unit Tests & Benchmarks
 */

#include "spacewarp_codec.h"

#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <random>
#include <string>
#include <vector>

using namespace wivrn;

namespace
{

void test_clip_plane_normalization()
{
	// Standard finite Z
	{
		auto c = normalize_spacewarp_clip_planes({0.05f, 0.05f}, {1000.0f, 1000.0f});
		assert(c.valid);
		assert(not c.reversed_z[0] and not c.reversed_z[1]);
		assert(not c.infinite_far);
		assert(std::abs(c.near_z[0] - 0.05f) < 1e-6f);
		assert(std::abs(c.far_z[0] - 1000.0f) < 1e-4f);
	}

	// Standard infinite Z
	{
		constexpr float inf = std::numeric_limits<float>::infinity();
		auto c = normalize_spacewarp_clip_planes({0.05f, 0.05f}, {inf, inf});
		assert(c.valid);
		assert(not c.reversed_z[0]);
		assert(c.infinite_far);
		assert(c.inv_z1[0] == 0.0f);
		assert(std::abs(c.far_z[0] - 1000.0f) < 1e-4f);
	}

	// Reversed finite Z (OpenXR nearZ > farZ)
	{
		auto c = normalize_spacewarp_clip_planes({500.0f, 500.0f}, {0.05f, 0.05f});
		assert(c.valid);
		assert(c.reversed_z[0] and c.reversed_z[1]);
		assert(not c.infinite_far);
		assert(std::abs(c.near_z[0] - 0.05f) < 1e-6f);
		assert(std::abs(c.far_z[0] - 500.0f) < 1e-4f);
	}

	// Reversed infinite Z (Unity DX11 style: nearZ = +inf, farZ = 0.05)
	{
		constexpr float inf = std::numeric_limits<float>::infinity();
		auto c = normalize_spacewarp_clip_planes({inf, inf}, {0.05f, 0.05f});
		assert(c.valid);
		assert(c.reversed_z[0] and c.reversed_z[1]);
		assert(c.infinite_far);
		assert(c.inv_z0[0] == 0.0f);
		assert(std::abs(c.inv_z1[0] - 20.0f) < 1e-4f);
		assert(std::abs(c.near_z[0] - 0.05f) < 1e-6f);
		assert(std::abs(c.far_z[0] - 1000.0f) < 1e-4f);
	}

	// Invalid inputs must be rejected
	{
		constexpr float nan = std::numeric_limits<float>::quiet_NaN();
		constexpr float inf = std::numeric_limits<float>::infinity();
		assert(not normalize_spacewarp_clip_planes({nan, 0.05f}, {100.0f, 100.0f}).valid);
		assert(not normalize_spacewarp_clip_planes({0.05f, 0.05f}, {nan, 100.0f}).valid);
		assert(not normalize_spacewarp_clip_planes({0.0f, 0.05f}, {100.0f, 100.0f}).valid);
		assert(not normalize_spacewarp_clip_planes({-0.1f, 0.05f}, {100.0f, 100.0f}).valid);
		assert(not normalize_spacewarp_clip_planes({1.0f, 1.0f}, {1.0f, 1.0f}).valid);
		assert(not normalize_spacewarp_clip_planes({inf, inf}, {inf, inf}).valid);
		assert(not normalize_spacewarp_clip_planes({0.05f, 0.05f}, {100.0f, 100.0f}, {0.5f, 0.0f}, {0.5f, 1.0f}).valid);
	}
}

void test_quantization_and_expansion()
{
	// Bit expansion endpoints & monotonicity
	for (uint8_t b: {uint8_t(10), uint8_t(12), uint8_t(14), uint8_t(16)})
	{
		const uint32_t qmax = (1u << b) - 1u;
		assert(spacewarp_expand_to_unorm16(0, b) == 0);
		assert(spacewarp_expand_to_unorm16(static_cast<uint16_t>(qmax), b) == 65535);
		uint16_t prev = 0;
		for (uint32_t q = 1; q <= qmax; ++q)
		{
			uint16_t expanded = spacewarp_expand_to_unorm16(static_cast<uint16_t>(q), b);
			assert(expanded >= prev);
			prev = expanded;
		}
	}

	// Log depth uniform relative accuracy at 12-bit over 0.05..1000m
	const float near_z = 0.05f;
	const float far_z = 1000.0f;
	for (float z: {0.05f, 0.1f, 0.5f, 1.0f, 2.5f, 10.0f, 50.0f, 250.0f, 999.0f})
	{
		uint16_t q12 = spacewarp_quantize_depth(z, near_z, far_z, spacewarp_depth_format::d16_log_depth, 12);
		float u = static_cast<float>(spacewarp_expand_to_unorm16(q12, 12)) / 65535.0f;
		float z_rec = spacewarp_dequantize_depth(u, near_z, far_z, spacewarp_depth_format::d16_log_depth);
		float rel_err = std::abs(z_rec - z) / z;
		assert(rel_err < 0.002f); // < 0.2% everywhere
	}
}

std::vector<uint16_t> make_room_scene(uint16_t w, uint16_t h, uint8_t bits)
{
	std::vector<uint16_t> buf(static_cast<size_t>(w) * h * 2u);
	constexpr float near_z = 0.05f;
	constexpr float far_z = 1000.0f;

	for (int eye = 0; eye < 2; ++eye)
	{
		const float ipd_shift = (eye == 0 ? -0.032f : 0.032f);
		for (uint16_t y = 0; y < h; ++y)
		{
			const float ny = (static_cast<float>(y) + 0.5f) / static_cast<float>(h) * 2.0f - 1.0f;
			for (uint16_t x = 0; x < w; ++x)
			{
				const float nx = (static_cast<float>(x) + 0.5f) / static_cast<float>(w) * 2.0f - 1.0f;

				// Tilted floor (ny > 0.25), ceiling (ny < -0.55), side walls, and back wall at 6m
				float z = 6.0f + 0.4f * nx;
				if (ny > 0.25f)
					z = std::min(z, 1.6f / (ny + 0.05f));
				else if (ny < -0.55f)
					z = std::min(z, 2.2f / (-ny + 0.05f));

				// Mid-ground pillar at 2.8m with stereo disparity
				const float px = nx - ipd_shift / 2.8f;
				if (px > -0.55f and px < -0.35f and ny > -0.5f and ny < 0.6f)
					z = std::min(z, 2.8f + 0.1f * (px + 0.45f));

				// Near floating avatar/hand sphere at 1.1m with curved depth + stereo disparity
				const float ax = nx - 0.15f - ipd_shift / 1.1f;
				const float ay = ny - 0.05f;
				const float r2 = ax * ax + ay * ay;
				if (r2 < 0.04f)
					z = std::min(z, 1.1f - 0.25f * std::sqrt(0.04f - r2));

				// Window opening to skybox at farZ
				if (nx > 0.35f and nx < 0.75f and ny > -0.4f and ny < 0.1f)
					z = far_z;

				buf[(static_cast<size_t>(eye) * h + y) * w + x] =
				        spacewarp_quantize_depth(z, near_z, far_z, spacewarp_depth_format::d16_log_depth, bits);
			}
		}
	}
	return buf;
}

std::vector<uint16_t> make_vr_crowd_scene(uint16_t w, uint16_t h, uint8_t bits)
{
	auto buf = make_room_scene(w, h, bits);
	constexpr float near_z = 0.05f;
	constexpr float far_z = 1000.0f;

	struct obj_sphere
	{
		float cx, cy, r, z_base, z_bulge;
	};
	// 24 deterministic overlapping curved foreground/midground avatars & props
	std::vector<obj_sphere> objs;
	std::mt19937 rng(777);
	std::uniform_real_distribution<float> ux(-0.85f, 0.85f);
	std::uniform_real_distribution<float> uy(-0.65f, 0.65f);
	std::uniform_real_distribution<float> ur(0.06f, 0.22f);
	std::uniform_real_distribution<float> uz(0.65f, 5.0f);
	for (int i = 0; i < 24; ++i)
		objs.push_back({ux(rng), uy(rng), ur(rng), uz(rng), 0.2f});

	for (int eye = 0; eye < 2; ++eye)
	{
		const float ipd_shift = (eye == 0 ? -0.032f : 0.032f);
		for (uint16_t y = 0; y < h; ++y)
		{
			const float ny = (static_cast<float>(y) + 0.5f) / static_cast<float>(h) * 2.0f - 1.0f;
			for (uint16_t x = 0; x < w; ++x)
			{
				const float nx = (static_cast<float>(x) + 0.5f) / static_cast<float>(w) * 2.0f - 1.0f;
				size_t idx = (static_cast<size_t>(eye) * h + y) * w + x;
				float best_z = spacewarp_dequantize_depth(
				        static_cast<float>(spacewarp_expand_to_unorm16(buf[idx], bits)) / 65535.0f,
				        near_z,
				        far_z,
				        spacewarp_depth_format::d16_log_depth);

				for (const auto & o: objs)
				{
					const float dx = nx - (o.cx + ipd_shift / o.z_base);
					const float dy = ny - o.cy;
					const float d2 = dx * dx + dy * dy;
					const float r2 = o.r * o.r;
					if (d2 < r2)
					{
						float z = o.z_base - o.z_bulge * std::sqrt(r2 - d2) / o.r;
						best_z = std::min(best_z, z);
					}
				}
				buf[idx] = spacewarp_quantize_depth(best_z, near_z, far_z, spacewarp_depth_format::d16_log_depth, bits);
			}
		}
	}
	return buf;
}

std::vector<uint16_t> make_noisy_worst_scene(uint16_t w, uint16_t h, uint8_t bits)
{
	auto buf = make_room_scene(w, h, bits);
	// Adversarial stress test: per-pixel uniform random jitter + periodic spikes
	std::mt19937 rng(42);
	std::uniform_int_distribution<int> jitter(-2, 2);
	const uint16_t qmax = static_cast<uint16_t>((1u << bits) - 1u);
	for (size_t i = 0; i < buf.size(); ++i)
	{
		int v = static_cast<int>(buf[i]) + jitter(rng);
		if ((i % 97) == 0)
			v = static_cast<int>(qmax / 3);
		buf[i] = static_cast<uint16_t>(std::clamp(v, 0, static_cast<int>(qmax)));
	}
	return buf;
}

void verify_roundtrip(
        spacewarp_codec_context & ctx,
        const std::vector<uint16_t> & src,
        uint16_t w,
        uint16_t h,
        uint8_t bits,
        spacewarp_compression comp)
{
	std::vector<uint8_t> compressed;
	uint32_t uncompressed_size = 0;
	assert(spacewarp_encode_depth(ctx, src, w, h, bits, comp, compressed, uncompressed_size));
	assert(uncompressed_size == static_cast<uint32_t>(w) * h * 4u);

	// 1) Bit-exact roundtrip without expansion
	std::vector<uint16_t> decoded;
	assert(spacewarp_decode_depth(ctx, compressed, uncompressed_size, w, h, bits, comp, false, decoded));
	assert(decoded == src);

	// 2) Exact expansion roundtrip for Vulkan R16_UNORM upload
	std::vector<uint16_t> expanded;
	assert(spacewarp_decode_depth(ctx, compressed, uncompressed_size, w, h, bits, comp, true, expanded));
	assert(expanded.size() == src.size());
	for (size_t i = 0; i < src.size(); ++i)
		assert(expanded[i] == spacewarp_expand_to_unorm16(src[i], bits));
}

void test_error_resilience(spacewarp_codec_context & ctx)
{
	auto src = make_room_scene(64, 64, 12);
	std::vector<uint8_t> compressed;
	uint32_t raw_size = 0;
	assert(spacewarp_encode_depth(ctx, src, 64, 64, 12, spacewarp_compression::zlib_med_bs, compressed, raw_size));

	std::vector<uint16_t> out;
	// Mismatched expected size
	assert(not spacewarp_decode_depth(ctx, compressed, raw_size + 4, 64, 64, 12, spacewarp_compression::zlib_med_bs, false, out));
	// Truncated stream
	assert(not spacewarp_decode_depth(ctx, std::span(compressed).first(compressed.size() / 2), raw_size, 64, 64, 12, spacewarp_compression::zlib_med_bs, false, out));
	// Empty stream
	assert(not spacewarp_decode_depth(ctx, {}, raw_size, 64, 64, 12, spacewarp_compression::zlib_med_bs, false, out));
	// Invalid precision / dimensions
	assert(not spacewarp_encode_depth(ctx, src, 64, 64, 7, spacewarp_compression::zlib_med_bs, compressed, raw_size));
	assert(not spacewarp_encode_depth(ctx, src, 8, 8, 12, spacewarp_compression::zlib_med_bs, compressed, raw_size));
}

void benchmark_scene(
        const char * name,
        const std::vector<uint16_t> & src,
        uint16_t w,
        uint16_t h,
        uint8_t bits,
        spacewarp_compression comp)
{
	spacewarp_codec_context enc_ctx;
	spacewarp_codec_context dec_ctx;
	std::vector<uint8_t> compressed;
	std::vector<uint16_t> decoded;
	uint32_t raw_size = 0;

	// Warmup
	assert(spacewarp_encode_depth(enc_ctx, src, w, h, bits, comp, compressed, raw_size));
	assert(spacewarp_decode_depth(dec_ctx, compressed, raw_size, w, h, bits, comp, true, decoded));

	constexpr int iters = 40;
	using clk = std::chrono::steady_clock;

	auto t0 = clk::now();
	for (int i = 0; i < iters; ++i)
		assert(spacewarp_encode_depth(enc_ctx, src, w, h, bits, comp, compressed, raw_size));
	auto t1 = clk::now();

	for (int i = 0; i < iters; ++i)
		assert(spacewarp_decode_depth(dec_ctx, compressed, raw_size, w, h, bits, comp, true, decoded));
	auto t2 = clk::now();

	const double enc_ms = std::chrono::duration<double, std::milli>(t1 - t0).count() / iters;
	const double dec_ms = std::chrono::duration<double, std::milli>(t2 - t1).count() / iters;
	const double ratio = static_cast<double>(raw_size) / static_cast<double>(compressed.size());
	const double mbps_45 = (static_cast<double>(compressed.size()) * 8.0 * 45.0) / 1e6;
	const double mbps_60 = (static_cast<double>(compressed.size()) * 8.0 * 60.0) / 1e6;
	const size_t shards = (compressed.size() + 1359u) / 1360u;

	std::printf("  %-22s %ux%u %2ub | raw=%6u B -> comp=%6zu B (%5.2fx, %2zu shards) | %5.2f Mbps @45fps (%5.2f @60fps) | enc=%5.2f ms dec=%5.2f ms\n",
	            name,
	            w,
	            h,
	            bits,
	            raw_size,
	            compressed.size(),
	            ratio,
	            shards,
	            mbps_45,
	            mbps_60,
	            enc_ms,
	            dec_ms);
}

} // namespace

int main()
{
	test_clip_plane_normalization();
	test_quantization_and_expansion();

	spacewarp_codec_context ctx;
	test_error_resilience(ctx);

	// Exhaustive bit-exact roundtrips
	for (uint8_t bits: {uint8_t(10), uint8_t(12), uint8_t(14), uint8_t(16)})
	{
		auto room = make_room_scene(128, 128, bits);
		verify_roundtrip(ctx, room, 128, 128, bits, spacewarp_compression::none);
		verify_roundtrip(ctx, room, 128, 128, bits, spacewarp_compression::zlib_med_bs);
		if (spacewarp_compression_supported(spacewarp_compression::lz4_med_bs))
			verify_roundtrip(ctx, room, 128, 128, bits, spacewarp_compression::lz4_med_bs);
	}

	// Edge patterns: all zero, all max, checkerboard, random
	{
		const uint16_t w = 64, h = 64;
		const uint8_t bits = 12;
		const uint16_t qmax = (1u << bits) - 1u;

		std::vector<uint16_t> zeros(w * h * 2u, 0);
		std::vector<uint16_t> maxes(w * h * 2u, qmax);
		std::vector<uint16_t> checker(w * h * 2u);
		std::vector<uint16_t> rnd(w * h * 2u);
		std::mt19937 rng(12345);
		for (size_t i = 0; i < checker.size(); ++i)
		{
			checker[i] = (i & 1u) ? qmax : 0u;
			rnd[i] = static_cast<uint16_t>(rng() & qmax);
		}
		verify_roundtrip(ctx, zeros, w, h, bits, spacewarp_compression::zlib_med_bs);
		verify_roundtrip(ctx, maxes, w, h, bits, spacewarp_compression::zlib_med_bs);
		verify_roundtrip(ctx, checker, w, h, bits, spacewarp_compression::zlib_med_bs);
		verify_roundtrip(ctx, rnd, w, h, bits, spacewarp_compression::zlib_med_bs);
	}

	// WVD1 v3 residual MV lossless codec & sentinel preservation
	{
		size_t samples = 0;
		const std::array<std::array<uint16_t, 4>, 2> ok_bbox = {{{10, 20, 90, 140}, {12, 20, 92, 140}}};
		assert(spacewarp_validate_mv_bboxes(ok_bbox, 384, 384, samples));
		assert(samples == (80u * 120u + 80u * 120u) * 2u);

		size_t bad_samples = 999;
		const std::array<std::array<uint16_t, 4>, 2> bad_bbox = {{{10, 20, 400, 140}, {0, 0, 0, 0}}};
		assert(not spacewarp_validate_mv_bboxes(bad_bbox, 384, 384, bad_samples));
		assert(bad_samples == 0);

		std::vector<int16_t> mv(samples, 0);
		for (size_t p = 0; p < samples / 2u; ++p)
		{
			if (p % 7 == 0)
			{
				mv[p * 2] = 0;
				mv[p * 2 + 1] = 0;
			}
			else if (p % 7 == 1)
			{
				mv[p * 2] = spacewarp_mv_zero_avatar_sentinel;
				mv[p * 2 + 1] = spacewarp_mv_zero_avatar_sentinel;
			}
			else
			{
				mv[p * 2] = static_cast<int16_t>(3277 - int(p % 31));
				mv[p * 2 + 1] = static_cast<int16_t>(-1638 + int(p % 17));
			}
		}
		mv[0] = 32767;
		mv[1] = -32767;

		for (auto mode: {spacewarp_compression::none, spacewarp_compression::zlib_med_bs})
		{
			std::vector<uint8_t> comp;
			std::vector<int16_t> dec;
			uint32_t raw_bytes = 0;
			assert(spacewarp_encode_residual_mv(ctx, mv, mode, comp, raw_bytes));
			assert(raw_bytes == mv.size() * sizeof(int16_t));
			assert(spacewarp_decode_residual_mv(ctx, comp, raw_bytes, mode, dec));
			assert(dec == mv);
		}
		if (spacewarp_compression_supported(spacewarp_compression::lz4_med_bs))
		{
			std::vector<uint8_t> comp;
			std::vector<int16_t> dec;
			uint32_t raw_bytes = 0;
			assert(spacewarp_encode_residual_mv(ctx, mv, spacewarp_compression::lz4_med_bs, comp, raw_bytes));
			assert(spacewarp_decode_residual_mv(ctx, comp, raw_bytes, spacewarp_compression::lz4_med_bs, dec));
			assert(dec == mv);
		}
	}

	std::printf("ALL spacewarp_codec unit assertions PASSED!\n\nBenchmarks (zlib_med_bs, host CPU):\n");
	benchmark_scene("room_384_12b", make_room_scene(384, 384, 12), 384, 384, 12, spacewarp_compression::zlib_med_bs);
	benchmark_scene("room_384_16b", make_room_scene(384, 384, 16), 384, 384, 16, spacewarp_compression::zlib_med_bs);
	benchmark_scene("vr_crowd_384_12b", make_vr_crowd_scene(384, 384, 12), 384, 384, 12, spacewarp_compression::zlib_med_bs);
	benchmark_scene("noisy_worst_384_12b", make_noisy_worst_scene(384, 384, 12), 384, 384, 12, spacewarp_compression::zlib_med_bs);
	benchmark_scene("room_256_12b", make_room_scene(256, 256, 12), 256, 256, 12, spacewarp_compression::zlib_med_bs);

	return 0;
}
