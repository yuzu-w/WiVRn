/*
 * WiVRn VR streaming - client SpaceWarp depth receiver unit tests
 *
 * Build & run (see docs/spacewarp/07-stage2-client-real-depth.md):
 *   g++ -std=c++23 -O2 -Wall -Wextra -Wpedantic -Wundef -Werror \
 *     -Wno-missing-field-initializers -Wno-unused-parameter -Wno-sign-compare \
 *     -Icommon -Iclient/scenes -Iserver/driver -isystem external \
 *     tests/test_spacewarp_depth_receiver.cpp client/scenes/spacewarp_depth_receiver.cpp \
 *     common/spacewarp_codec.cpp common/smp.cpp common/crypto.cpp \
 *     -lz -lcrypto -lspdlog -lfmt -pthread -o /tmp/test_spacewarp_depth_receiver
 *   /tmp/test_spacewarp_depth_receiver
 *
 * server/driver/spacewarp_sharding.h is only included (read-only) to produce shards exactly
 * like the server does.
 */

#include "spacewarp_codec.h"
#include "spacewarp_depth_receiver.h"
#include "spacewarp_sharding.h"
#include "wivrn_packets.h"
#include "wivrn_serialization.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <random>
#include <thread>
#include <vector>

using namespace wivrn;

#define CHECK(cond)                                                                       \
	do                                                                                    \
	{                                                                                     \
		if (not(cond))                                                                    \
		{                                                                                 \
			std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
			std::exit(1);                                                                 \
		}                                                                                 \
	} while (false)

namespace
{
using shard_t = to_headset::spacewarp_data_shard;
using receiver = spacewarp_depth_receiver;

// Mirror of wivrn::encoded_depth_frame (server/compositor/depth_capture.h pulls Vulkan headers)
struct fake_encoded_depth_frame
{
	uint64_t frame_idx = 0;
	uint16_t width = 0;
	uint16_t height = 0;
	std::array<float, 2> near_z{0.05f, 0.05f};
	std::array<float, 2> far_z{1000.0f, 1000.0f};
	uint32_t uncompressed_size = 0;
	spacewarp_depth_format depth_format = spacewarp_depth_format::d16_log_depth;
	spacewarp_compression compression = spacewarp_compression::zlib_med_bs;
	uint8_t precision_bits = spacewarp_default_precision_bits;
	uint8_t flags = 0;
	std::optional<shard_t::app_delta_t> app_delta;
	std::optional<shard_t::residual_mv_t> residual_mv;
	std::span<const uint8_t> compressed_payload;
};

std::vector<uint8_t> flatten(serialization_packet & p)
{
	std::vector<uint8_t> out;
	for (const auto & span: static_cast<std::vector<std::span<uint8_t>> &>(p))
		out.insert(out.end(), span.begin(), span.end());
	return out;
}

// Serialize + deserialize, as the network thread would: payload then points into shard.data
shard_t wire(const shard_t & s)
{
	serialization_packet p;
	p.serialize(s);
	auto bytes = flatten(p);
	std::shared_ptr<uint8_t[]> memory(new uint8_t[bytes.size()]);
	std::memcpy(memory.get(), bytes.data(), bytes.size());
	deserialization_packet d(memory, std::span<uint8_t>(memory.get(), bytes.size()));
	shard_t out = d.deserialize<shard_t>();
	CHECK(d.empty());
	return out;
}

struct test_frame
{
	uint64_t frame_idx = 0;
	uint16_t width = 0;
	uint16_t height = 0;
	uint8_t precision_bits = 12;
	spacewarp_compression compression = spacewarp_compression::zlib_med_bs;
	std::vector<uint16_t> codes;    // exact precision_bits codes
	std::vector<uint8_t> compressed; // owns the payload the shards reference
	std::vector<shard_t> shards;     // already round-tripped through serialization
};

test_frame make_frame(uint64_t frame_idx,
                      uint16_t w,
                      uint16_t h,
                      uint32_t seed,
                      size_t max_payload = shard_t::max_payload_size,
                      spacewarp_compression compression = spacewarp_compression::zlib_med_bs,
                      uint8_t flags = 0)
{
	test_frame f;
	f.frame_idx = frame_idx;
	f.width = w;
	f.height = h;
	f.compression = compression;

	std::mt19937 rng(seed);
	std::uniform_int_distribution<int> noise(-40, 40);
	f.codes.resize(size_t(w) * h * 2);
	for (uint32_t eye = 0; eye < 2; ++eye)
	{
		for (uint32_t y = 0; y < h; ++y)
		{
			for (uint32_t x = 0; x < w; ++x)
			{
				const float z = 0.3f + 8.0f * float(x + y + eye * 7) / float(w + h);
				int q = spacewarp_quantize_depth(z, 0.05f, 1000.0f, spacewarp_depth_format::d16_log_depth, f.precision_bits);
				q = std::clamp(q + noise(rng), 0, (1 << f.precision_bits) - 1);
				f.codes[eye * size_t(w) * h + size_t(y) * w + x] = uint16_t(q);
			}
		}
	}

	spacewarp_codec_context ctx;
	uint32_t uncompressed = 0;
	CHECK(spacewarp_encode_depth(ctx, f.codes, w, h, f.precision_bits, compression, f.compressed, uncompressed));
	CHECK(uncompressed == 4u * w * h);

	fake_encoded_depth_frame enc{
	        .frame_idx = frame_idx,
	        .width = w,
	        .height = h,
	        .near_z = {0.05f, 0.06f},
	        .far_z = {1000.0f, 900.0f},
	        .uncompressed_size = uncompressed,
	        .depth_format = spacewarp_depth_format::d16_log_depth,
	        .compression = compression,
	        .precision_bits = f.precision_bits,
	        .flags = flags,
	        .compressed_payload = f.compressed,
	};
	const size_t n = spacewarp_emit_shards(enc, max_payload, [&](const shard_t & s) { f.shards.push_back(wire(s)); });
	CHECK(n == f.shards.size());
	CHECK(n > 0);
	return f;
}

shard_t copy(const shard_t & s)
{
	return wire(s);
}

void check_pixels(const decoded_depth_frame & d, const test_frame & f)
{
	CHECK(d.valid);
	CHECK(d.frame_idx == f.frame_idx);
	CHECK(d.width == f.width);
	CHECK(d.height == f.height);
	CHECK(d.precision_bits == f.precision_bits);
	CHECK(d.depth_format == spacewarp_depth_format::d16_log_depth);
	CHECK(d.near_z[0] == 0.05f and d.near_z[1] == 0.06f);
	CHECK(d.far_z[0] == 1000.0f and d.far_z[1] == 900.0f);
	CHECK(d.pixels.size() == f.codes.size());
	for (size_t i = 0; i < f.codes.size(); ++i)
		CHECK(d.pixels[i] == spacewarp_expand_to_unorm16(f.codes[i], f.precision_bits));
}

void push_all(receiver & r, const test_frame & f)
{
	for (const auto & s: f.shards)
		r.push_shard(copy(s));
}

void test_multi_shard_in_order()
{
	receiver r(receiver::threading::inline_decode);
	auto f = make_frame(100, 96, 80, 1);
	CHECK(f.shards.size() >= 4);

	for (size_t i = 0; i + 1 < f.shards.size(); ++i)
	{
		r.push_shard(copy(f.shards[i]));
		CHECK(r.lookup(100) == nullptr); // incomplete
	}
	r.push_shard(copy(f.shards.back()));

	auto d = r.lookup(100);
	CHECK(d);
	check_pixels(*d, f);
	CHECK(not d->discontinuity());
	CHECK(r.lookup(101) == nullptr);
	CHECK(r.lookup(92) == nullptr); // same ring slot, different frame
	CHECK(r.active(std::chrono::seconds(1)));

	auto st = r.get_stats();
	CHECK(st.frames_decoded == 1);
	CHECK(st.shards_received == f.shards.size());
	std::printf("[PASS] multi-shard in-order reassembly + zlib_med_bs decode (%zu shards, %zu B)\n", f.shards.size(), f.compressed.size());
}

void test_out_of_order()
{
	receiver r(receiver::threading::inline_decode);
	auto f = make_frame(7, 64, 64, 2);
	CHECK(f.shards.size() >= 3);

	std::vector<size_t> order(f.shards.size());
	for (size_t i = 0; i < order.size(); ++i)
		order[i] = i;
	std::mt19937 rng(42);
	std::shuffle(order.begin(), order.end(), rng);
	// Make sure shard 0 (header) is not first
	if (order.front() == 0)
		std::swap(order.front(), order.back());

	for (size_t i = 0; i < order.size(); ++i)
	{
		CHECK(r.lookup(7) == nullptr);
		r.push_shard(copy(f.shards[order[i]]));
	}
	auto d = r.lookup(7);
	CHECK(d);
	check_pixels(*d, f);

	// Two frames interleaved
	receiver r2(receiver::threading::inline_decode);
	auto a = make_frame(20, 64, 48, 3);
	auto b = make_frame(21, 64, 48, 4);
	const size_t n = std::max(a.shards.size(), b.shards.size());
	for (size_t i = n; i-- > 0;)
	{
		if (i < b.shards.size())
			r2.push_shard(copy(b.shards[i]));
		if (i < a.shards.size())
			r2.push_shard(copy(a.shards[i]));
	}
	CHECK(r2.lookup(20));
	CHECK(r2.lookup(21));
	check_pixels(*r2.lookup(20), a);
	check_pixels(*r2.lookup(21), b);
	std::printf("[PASS] out-of-order shards (shuffled, header last-ish) and interleaved frames\n");
}

void test_duplicate_guard()
{
	receiver r(receiver::threading::inline_decode);
	auto f = make_frame(50, 64, 64, 5);
	const size_t n = f.shards.size();
	CHECK(n >= 3);

	// All but the last shard, with every shard duplicated: received_count must not reach total
	for (size_t i = 0; i + 1 < n; ++i)
	{
		r.push_shard(copy(f.shards[i]));
		r.push_shard(copy(f.shards[i]));
	}
	r.push_shard(copy(f.shards[0]));
	CHECK(r.lookup(50) == nullptr);
	CHECK(r.get_stats().shards_duplicate == n); // (n - 1) + 1

	r.push_shard(copy(f.shards.back()));
	auto d = r.lookup(50);
	CHECK(d);
	check_pixels(*d, f);

	// Late duplicate after completion: dropped, frame not re-published
	const auto before = r.get_stats();
	r.push_shard(copy(f.shards[1]));
	const auto after = r.get_stats();
	CHECK(after.shards_duplicate == before.shards_duplicate + 1);
	CHECK(after.frames_decoded == before.frames_decoded);
	CHECK(r.lookup(50) == d);
	std::printf("[PASS] duplicate UDP shard guard (before counting, and after completion)\n");
}

void test_discontinuity_only()
{
	receiver r(receiver::threading::inline_decode);
	fake_encoded_depth_frame enc{
	        .frame_idx = 300,
	        .flags = uint8_t(spacewarp_flag_discontinuity | spacewarp_flag_external_src),
	};
	std::vector<shard_t> shards;
	CHECK(spacewarp_emit_shards(enc, shard_t::max_payload_size, [&](const shard_t & s) { shards.push_back(wire(s)); }) == 1);
	CHECK(shards[0].total_shards == 1 and shards[0].shard_idx == 0);
	CHECK(shards[0].header and shards[0].header->uncompressed_size == 0);

	r.push_shard(std::move(shards[0]));
	auto d = r.lookup(300);
	CHECK(d);
	CHECK(not d->valid);
	CHECK(d->discontinuity());
	CHECK(d->flags & spacewarp_flag_external_src);
	CHECK(d->pixels.empty());
	CHECK(r.get_stats().frames_discontinuity == 1);

	// uncompressed_size == 0 without the discontinuity flag: rejected
	shard_t bad{
	        .frame_idx = 301,
	        .shard_idx = 0,
	        .total_shards = 1,
	        .header = shard_t::header_t{
	                .width = 0,
	                .height = 0,
	                .near_z = {0.05f, 0.05f},
	                .far_z = {1000.f, 1000.f},
	                .uncompressed_size = 0,
	                .depth_format = spacewarp_depth_format::d16_log_depth,
	                .compression = spacewarp_compression::zlib_med_bs,
	                .precision_bits = 12,
	                .flags = 0,
	        },
	        .payload = {},
	        .data = {},
	};
	r.push_shard(wire(bad));
	CHECK(r.lookup(301) == nullptr);

	// Discontinuity flag on a real frame (first frame after a source change): decoded normally
	auto f = make_frame(302, 64, 64, 6, shard_t::max_payload_size, spacewarp_compression::zlib_med_bs, spacewarp_flag_discontinuity);
	push_all(r, f);
	auto d2 = r.lookup(302);
	CHECK(d2 and d2->valid and d2->discontinuity());
	check_pixels(*d2, f);
	std::printf("[PASS] discontinuity-only shard marker, flagged full frame, flagless empty frame rejected\n");
}

void test_corrupt_shard0()
{
	auto base = make_frame(1000, 64, 64, 7);
	CHECK(base.shards.size() >= 2);

	struct corruption
	{
		const char * name;
		void (*apply)(shard_t::header_t &);
	};
	const corruption cases[] = {
	        {"precision_bits=9", [](shard_t::header_t & h) { h.precision_bits = 9; }},
	        {"precision_bits=17", [](shard_t::header_t & h) { h.precision_bits = 17; }},
	        {"near_z=0", [](shard_t::header_t & h) { h.near_z[0] = 0.0f; }},
	        {"near_z<0", [](shard_t::header_t & h) { h.near_z[1] = -1.0f; }},
	        {"near_z=NaN", [](shard_t::header_t & h) { h.near_z[0] = std::numeric_limits<float>::quiet_NaN(); }},
	        {"far_z=inf", [](shard_t::header_t & h) { h.far_z[1] = std::numeric_limits<float>::infinity(); }},
	        {"far_z<=near_z", [](shard_t::header_t & h) { h.far_z[0] = h.near_z[0]; }},
	        {"uncompressed_size mismatch", [](shard_t::header_t & h) { h.uncompressed_size += 4; }},
	        {"width too small", [](shard_t::header_t & h) { h.width = 8; h.uncompressed_size = 4u * h.width * h.height; }},
	        {"height too large", [](shard_t::header_t & h) { h.height = 2048; h.uncompressed_size = 4u * h.width * h.height; }},
	        {"bad depth_format", [](shard_t::header_t & h) { h.depth_format = spacewarp_depth_format(7); }},
	        {"bad compression", [](shard_t::header_t & h) { h.compression = spacewarp_compression(9); }},
	};

	for (const auto & c: cases)
	{
		receiver r(receiver::threading::inline_decode);
		shard_t s0 = copy(base.shards[0]);
		c.apply(*s0.header);
		r.push_shard(std::move(s0));
		for (size_t i = 1; i < base.shards.size(); ++i)
			r.push_shard(copy(base.shards[i]));
		if (r.lookup(1000) != nullptr)
		{
			std::fprintf(stderr, "corruption not rejected: %s\n", c.name);
			std::exit(1);
		}
		const auto st = r.get_stats();
		CHECK(st.frames_rejected == 1);
		CHECK(st.frames_decoded == 0);
		// The receiver keeps working for the next frame
		auto next = make_frame(1001, 64, 64, 8);
		push_all(r, next);
		CHECK(r.lookup(1001));
	}

	// Shard 0 without a header
	{
		receiver r(receiver::threading::inline_decode);
		shard_t s0 = copy(base.shards[0]);
		s0.header.reset();
		r.push_shard(std::move(s0));
		for (size_t i = 1; i < base.shards.size(); ++i)
			r.push_shard(copy(base.shards[i]));
		CHECK(r.lookup(1000) == nullptr);
	}

	// Corrupt payload: passes header validation, fails decompression
	{
		receiver r(receiver::threading::inline_decode);
		auto f = make_frame(1002, 64, 64, 9);
		for (size_t i = 0; i < f.shards.size(); ++i)
		{
			shard_t s = copy(f.shards[i]);
			if (i == f.shards.size() / 2)
				for (auto & b: s.payload)
					b ^= 0x5a;
			r.push_shard(std::move(s));
		}
		CHECK(r.lookup(1002) == nullptr);
		CHECK(r.get_stats().frames_decode_failed == 1);
	}

	// Per-shard consistency
	{
		receiver r(receiver::threading::inline_decode);
		shard_t s = copy(base.shards[1]);
		s.total_shards = 0;
		r.push_shard(std::move(s));
		s = copy(base.shards[1]);
		s.shard_idx = s.total_shards;
		r.push_shard(std::move(s));
		s = copy(base.shards[1]);
		s.total_shards = shard_t::max_shards + 1;
		r.push_shard(std::move(s));
		CHECK(r.get_stats().shards_invalid == 3);

		// total_shards disagreeing with the slot
		r.push_shard(copy(base.shards[0]));
		s = copy(base.shards[1]);
		s.total_shards = uint16_t(s.total_shards + 1);
		r.push_shard(std::move(s));
		CHECK(r.get_stats().shards_invalid == 4);
		for (size_t i = 1; i < base.shards.size(); ++i)
			r.push_shard(copy(base.shards[i]));
		CHECK(r.lookup(1000));
		check_pixels(*r.lookup(1000), base);
	}
	std::printf("[PASS] corrupt shard-0 header rejection (%zu cases), missing header, corrupt payload, per-shard consistency\n", std::size(cases));
}

void test_codec_variants()
{
	// compression none, multi shard
	{
		receiver r(receiver::threading::inline_decode);
		auto f = make_frame(5, 32, 32, 10, shard_t::max_payload_size, spacewarp_compression::none);
		CHECK(f.shards.size() == (4u * 32 * 32 + shard_t::max_payload_size - 1) / shard_t::max_payload_size);
		push_all(r, f);
		CHECK(r.lookup(5));
		check_pixels(*r.lookup(5), f);
	}
	// TCP mode: a single large shard
	{
		receiver r(receiver::threading::inline_decode);
		auto f = make_frame(6, 128, 128, 11, std::numeric_limits<uint32_t>::max());
		CHECK(f.shards.size() == 1);
		CHECK(f.shards[0].payload.size() > shard_t::max_payload_size);
		push_all(r, f);
		CHECK(r.lookup(6));
		check_pixels(*r.lookup(6), f);
	}
	if (spacewarp_compression_supported(spacewarp_compression::lz4_med_bs))
	{
		receiver r(receiver::threading::inline_decode);
		auto f = make_frame(7, 64, 64, 12, shard_t::max_payload_size, spacewarp_compression::lz4_med_bs);
		push_all(r, f);
		CHECK(r.lookup(7));
		check_pixels(*r.lookup(7), f);
		std::printf("       lz4_med_bs supported and verified\n");
	}
	else
	{
		std::printf("       lz4_med_bs not compiled in: rejection checked in corrupt-header test\n");
	}
	std::printf("[PASS] spacewarp_codec round-trip through the receiver (none multi-shard, zlib TCP single shard)\n");
}

void test_ring_eviction()
{
	receiver r(receiver::threading::inline_decode);
	std::vector<test_frame> frames;
	for (uint64_t i = 0; i < receiver::decoded_ring_size + 2; ++i)
	{
		frames.push_back(make_frame(i, 32, 32, uint32_t(100 + i)));
		push_all(r, frames.back());
	}
	// 0 and 1 were overwritten by 8 and 9
	CHECK(r.lookup(0) == nullptr);
	CHECK(r.lookup(1) == nullptr);
	for (uint64_t i = 2; i < receiver::decoded_ring_size + 2; ++i)
	{
		auto d = r.lookup(i);
		CHECK(d);
		check_pixels(*d, frames[i]);
	}

	// A held frame stays valid after eviction (render thread keeps its shared_ptr)
	auto held = r.lookup(9);
	for (uint64_t i = 10; i < 30; ++i)
		push_all(r, make_frame(i, 32, 32, uint32_t(100 + i)));
	CHECK(r.lookup(9) == nullptr);
	check_pixels(*held, frames[9]);
	std::printf("[PASS] decoded ring eviction (size %zu) and pooled frame lifetime\n", receiver::decoded_ring_size);
}

void test_stale_and_slot_eviction()
{
	receiver r(receiver::threading::inline_decode);
	auto old_frame = make_frame(10, 64, 64, 13);
	auto newer = make_frame(20, 64, 64, 14);

	// Start frame 10, then frame 20 arrives: 10 is now too old and is abandoned
	r.push_shard(copy(old_frame.shards[0]));
	push_all(r, newer);
	for (size_t i = 1; i < old_frame.shards.size(); ++i)
		r.push_shard(copy(old_frame.shards[i]));
	CHECK(r.lookup(10) == nullptr);
	CHECK(r.lookup(20));
	auto st = r.get_stats();
	CHECK(st.frames_evicted_incomplete == 1);
	CHECK(st.shards_stale == old_frame.shards.size() - 1);

	// All assembly slots busy with incomplete frames 40..43, then frame 44 arrives:
	// 40 falls out of the max_frame_age window and its slot is reused
	receiver r2(receiver::threading::inline_decode);
	std::vector<test_frame> fs;
	for (uint64_t i = 0; i < receiver::assembly_slot_count + 1; ++i)
		fs.push_back(make_frame(40 + i, 64, 64, uint32_t(200 + i)));
	for (size_t k = 0; k < receiver::assembly_slot_count; ++k)
		r2.push_shard(copy(fs[k].shards[0]));
	CHECK(r2.get_stats().frames_evicted_incomplete == 0);
	push_all(r2, fs[4]);
	CHECK(r2.lookup(44));
	CHECK(r2.get_stats().frames_evicted_incomplete == 1);
	// 41..43 can still complete
	for (size_t k = 1; k < 4; ++k)
		for (size_t i = 1; i < fs[k].shards.size(); ++i)
			r2.push_shard(copy(fs[k].shards[i]));
	CHECK(r2.lookup(41) and r2.lookup(42) and r2.lookup(43));
	check_pixels(*r2.lookup(42), fs[2]);

	// Backward jump (new stream): receiver resets and accepts the new frames
	receiver r3(receiver::threading::inline_decode);
	push_all(r3, make_frame(5000, 32, 32, 15));
	auto restart = make_frame(1, 32, 32, 16);
	push_all(r3, restart);
	CHECK(r3.lookup(1));
	CHECK(r3.lookup(5000) == nullptr);
	std::printf("[PASS] stale frame drop, assembly slot eviction, frame index reset\n");
}

void test_worker_thread()
{
	receiver r; // worker mode
	std::vector<test_frame> frames;
	for (uint64_t i = 0; i < 6; ++i)
		frames.push_back(make_frame(600 + i, 96, 96, uint32_t(300 + i)));

	for (auto & f: frames)
	{
		push_all(r, f);
		r.flush(); // otherwise the bounded queue may drop frames by design
	}
	for (auto & f: frames)
	{
		auto d = r.lookup(f.frame_idx);
		CHECK(d);
		check_pixels(*d, f);
	}

	// Bounded queue: pushing faster than decoding never blocks, older pending frames may be dropped
	std::thread producer([&]() {
		for (uint64_t i = 0; i < 40; ++i)
			push_all(r, make_frame(700 + i, 32, 32, uint32_t(400 + i)));
	});
	// Render thread hammering lookup concurrently
	size_t hits = 0;
	for (int i = 0; i < 20000; ++i)
		if (r.lookup(700 + uint64_t(i % 40)))
			++hits;
	producer.join();
	r.flush();
	CHECK(r.lookup(739));
	const auto st = r.get_stats();
	CHECK(st.frames_decoded + st.frames_dropped_queue >= 46);
	std::printf("[PASS] worker thread decode, concurrent lookup (%zu hits), bounded queue (dropped %llu)\n",
	            hits,
	            static_cast<unsigned long long>(st.frames_dropped_queue));

	r.reset();
	CHECK(r.lookup(739) == nullptr);
	CHECK(not r.active(std::chrono::seconds(10)));
}

void test_app_delta_roundtrip_and_validation()
{
	// Valid app_delta round-trip
	{
		receiver r(receiver::threading::inline_decode);
		auto f = make_frame(50, 64, 64, 77);
		f.shards[0].header->app_delta = shard_t::app_delta_t{
		        .prev_frame_idx = 49,
		        .pose = {
		                .orientation = {0.0f, 0.0f, 0.0f, 1.0f},
		                .position = {-0.1f, 0.02f, 0.3f},
		        },
		};
		for (auto & s: f.shards)
			r.push_shard(copy(s));
		auto d = r.lookup(50);
		CHECK(d);
		CHECK(d->app_delta.has_value());
		CHECK(d->app_delta->prev_frame_idx == 49);
		CHECK(d->app_delta->pose.position.x == -0.1f);
		CHECK(d->app_delta->pose.orientation.w == 1.0f);
	}

	// Reject prev_frame_idx == frame_idx, NaN pose, and zero quaternion
	auto expect_reject = [](uint64_t frame_idx, shard_t::app_delta_t bad) {
		receiver r(receiver::threading::inline_decode);
		auto f = make_frame(frame_idx, 32, 32, 78);
		f.shards[0].header->app_delta = bad;
		for (auto & s: f.shards)
			r.push_shard(copy(s));
		CHECK(r.lookup(frame_idx) == nullptr);
		CHECK(r.get_stats().frames_rejected == 1);
	};

	expect_reject(60, {.prev_frame_idx = 60, .pose = {.orientation = {0, 0, 0, 1}, .position = {0, 0, 0}}});
	expect_reject(61, {.prev_frame_idx = 60, .pose = {.orientation = {0, 0, 0, 1}, .position = {std::numeric_limits<float>::quiet_NaN(), 0, 0}}});
	expect_reject(62, {.prev_frame_idx = 61, .pose = {.orientation = {0, 0, 0, 0}, .position = {0, 0, 0}}});
	std::printf("[PASS] app_delta round-trip and malformed app_delta rejection\n");
}

void test_hands_and_overlays_roundtrip_and_validation()
{
	// Valid hands + quad/cylinder overlays round-trip
	{
		receiver r(receiver::threading::inline_decode);
		auto f = make_frame(80, 64, 64, 91);
		f.shards[0].header->hands[0] = XrPosef{.orientation = {0, 0, 0, 1}, .position = {-0.2f, 1.1f, -0.3f}};
		f.shards[0].header->hands[1] = XrPosef{.orientation = {0, 0, 0, 1}, .position = {0.2f, 1.1f, -0.3f}};
		f.shards[0].header->overlays = {
		        shard_t::overlay_t{
		                .kind = shard_t::overlay_t::kind_t::quad,
		                .flags = shard_t::overlay_t::flag_eye_left | shard_t::overlay_t::flag_eye_right,
		                .pose = {.orientation = {0, 0, 0, 1}, .position = {0.0f, 1.5f, -1.2f}},
		                .params = {1.0f, 0.6f, 0.0f},
		        },
		        shard_t::overlay_t{
		                .kind = shard_t::overlay_t::kind_t::cylinder,
		                .flags = shard_t::overlay_t::flag_view_space | shard_t::overlay_t::flag_eye_left | shard_t::overlay_t::flag_eye_right,
		                .pose = {.orientation = {0, 0, 0, 1}, .position = {0.0f, 0.0f, 0.0f}},
		                .params = {2.0f, 1.2f, 1.5f},
		        },
		};
		for (auto & s: f.shards)
			r.push_shard(copy(s));
		auto d = r.lookup(80);
		CHECK(d);
		CHECK(d->hands[0].has_value() and d->hands[0]->position.x == -0.2f);
		CHECK(d->hands[1].has_value() and d->hands[1]->position.x == 0.2f);
		CHECK(d->overlays.size() == 2);
		CHECK(d->overlays[0].kind == shard_t::overlay_t::kind_t::quad);
		CHECK(d->overlays[1].kind == shard_t::overlay_t::kind_t::cylinder);
		CHECK((d->overlays[1].flags & shard_t::overlay_t::flag_view_space) != 0);
	}

	// Reject malformed hand pose, oversized overlay list, and invalid overlay dimensions
	{
		receiver r(receiver::threading::inline_decode);
		auto f = make_frame(81, 32, 32, 92);
		f.shards[0].header->hands[0] = XrPosef{.orientation = {0, 0, 0, 0}, .position = {0, 0, 0}};
		for (auto & s: f.shards)
			r.push_shard(copy(s));
		CHECK(r.lookup(81) == nullptr);
		CHECK(r.get_stats().frames_rejected == 1);
	}
	{
		receiver r(receiver::threading::inline_decode);
		auto f = make_frame(82, 32, 32, 93);
		f.shards[0].header->overlays.assign(shard_t::max_overlays + 1,
		                                    shard_t::overlay_t{
		                                            .kind = shard_t::overlay_t::kind_t::quad,
		                                            .flags = shard_t::overlay_t::flag_eye_left | shard_t::overlay_t::flag_eye_right,
		                                            .pose = {.orientation = {0, 0, 0, 1}, .position = {0, 0, -1}},
		                                            .params = {1, 1, 0},
		                                    });
		for (auto & s: f.shards)
			r.push_shard(copy(s));
		CHECK(r.lookup(82) == nullptr);
		CHECK(r.get_stats().frames_rejected == 1);
	}
	{
		receiver r(receiver::threading::inline_decode);
		auto f = make_frame(83, 32, 32, 94);
		f.shards[0].header->overlays = {
		        shard_t::overlay_t{
		                .kind = shard_t::overlay_t::kind_t::quad,
		                .flags = shard_t::overlay_t::flag_eye_left | shard_t::overlay_t::flag_eye_right,
		                .pose = {.orientation = {0, 0, 0, 1}, .position = {0, 0, -1}},
		                .params = {-1.0f, 1.0f, 0.0f},
		        },
		};
		for (auto & s: f.shards)
			r.push_shard(copy(s));
		CHECK(r.lookup(83) == nullptr);
		CHECK(r.get_stats().frames_rejected == 1);
	}
	std::printf("[PASS] hands & overlays round-trip and malformed metadata rejection\n");
}

void test_residual_mv_roundtrip_and_validation()
{
	spacewarp_codec_context codec;
	const uint16_t w = 64, h = 64;
	std::vector<uint16_t> depth(w * h * 2u, 1024);
	std::vector<uint8_t> combined;
	uint32_t depth_raw = 0;
	CHECK(spacewarp_encode_depth(codec, depth, w, h, 12, spacewarp_compression::zlib_med_bs, combined, depth_raw));

	const std::array<std::array<uint16_t, 4>, 2> bbox = {{{8, 12, 24, 28}, {10, 12, 26, 28}}};
	size_t mv_samples = 0;
	CHECK(spacewarp_validate_mv_bboxes(bbox, w, h, mv_samples));
	std::vector<int16_t> mv(mv_samples);
	for (size_t p = 0; p < mv_samples / 2u; ++p)
	{
		if (p == 0)
		{
			mv[p * 2] = 0;
			mv[p * 2 + 1] = 0;
		}
		else if (p == 1)
		{
			mv[p * 2] = spacewarp_mv_zero_avatar_sentinel;
			mv[p * 2 + 1] = spacewarp_mv_zero_avatar_sentinel;
		}
		else
		{
			mv[p * 2] = 3277;
			mv[p * 2 + 1] = -3277;
		}
	}
	std::vector<uint8_t> mv_comp;
	uint32_t mv_raw = 0;
	CHECK(spacewarp_encode_residual_mv(codec, mv, spacewarp_compression::zlib_med_bs, mv_comp, mv_raw));
	combined.insert(combined.end(), mv_comp.begin(), mv_comp.end());

	fake_encoded_depth_frame fake{
	        .frame_idx = 200,
	        .width = w,
	        .height = h,
	        .uncompressed_size = depth_raw,
	        .depth_format = spacewarp_depth_format::d16_log_depth,
	        .compression = spacewarp_compression::zlib_med_bs,
	        .precision_bits = 12,
	        .flags = spacewarp_flag_external_src | spacewarp_flag_has_mv,
	        .residual_mv = shard_t::residual_mv_t{
	                .width = w,
	                .height = h,
	                .bbox = bbox,
	                .max_abs_ndc = 2.0f,
	                .compressed_size = static_cast<uint32_t>(mv_comp.size()),
	                .uncompressed_size = mv_raw,
	        },
	        .compressed_payload = combined,
	};

	std::vector<shard_t> shards;
	CHECK(spacewarp_emit_shards(fake, shard_t::max_payload_size, [&](shard_t && s) {
		shards.push_back(wire(s));
	}) >= 1);

	{
		receiver r(receiver::threading::inline_decode);
		for (auto & s: shards)
			r.push_shard(copy(s));
		auto out = r.lookup(200);
		CHECK(out != nullptr and out->valid);
		CHECK(out->has_residual_mv);
		CHECK(out->ready_at.time_since_epoch().count() > 0);
		CHECK((out->flags & spacewarp_flag_mv_absolute) == 0);
		CHECK(out->mv_width == w and out->mv_height == h);
		CHECK(out->mv_bbox == bbox);
		CHECK(out->mv_pixels == mv);
		CHECK(out->mv_pixels[0] == 0 and out->mv_pixels[1] == 0);
		CHECK(out->mv_pixels[2] == spacewarp_mv_zero_avatar_sentinel and out->mv_pixels[3] == spacewarp_mv_zero_avatar_sentinel);
	}

	// Carry absolute mode through actual sharding, serialization and decompression.
	fake.flags |= spacewarp_flag_mv_absolute;
	for (bool corrupt: {false, true})
	{
		receiver r(receiver::threading::inline_decode);
		if (corrupt)
			std::fill(combined.end() - mv_comp.size(), combined.end(), 0xff);
		CHECK(spacewarp_emit_shards(fake, shard_t::max_payload_size, [&](shard_t && s) {
			r.push_shard(wire(s));
		}) >= 1);
		auto out = r.lookup(200);
		CHECK(out and out->valid);
		CHECK(out->has_residual_mv == !corrupt);
		CHECK((out->flags & spacewarp_mv_flags) == (corrupt ? 0 : spacewarp_mv_flags));
		if (not corrupt)
			CHECK(out->mv_pixels == mv);
	}

	// Malformed residual_mv bbox must be rejected at shard 0 validation
	{
		receiver r(receiver::threading::inline_decode);
		auto bad_shards = shards;
		bad_shards[0].header->residual_mv->bbox[0][2] = 999;
		for (auto & s: bad_shards)
			r.push_shard(copy(s));
		CHECK(r.lookup(200) == nullptr);
		CHECK(r.get_stats().frames_rejected == 1);
	}
	std::printf("[PASS] residual_mv reassembly, decode, sentinel preservation, and malformed metadata rejection\n");
}
} // namespace

int main()
{
	test_multi_shard_in_order();
	test_out_of_order();
	test_duplicate_guard();
	test_discontinuity_only();
	test_corrupt_shard0();
	test_codec_variants();
	test_ring_eviction();
	test_stale_and_slot_eviction();
	test_worker_thread();
	test_app_delta_roundtrip_and_validation();
	test_hands_and_overlays_roundtrip_and_validation();
	test_residual_mv_roundtrip_and_validation();
	std::printf("ALL spacewarp_depth_receiver tests PASSED\n");
	return 0;
}
