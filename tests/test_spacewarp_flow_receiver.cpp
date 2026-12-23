/*
 * WiVRn VR streaming - Stage 2B spacewarp_flow_receiver unit tests
 *
 * Build & run:
 *   g++ -std=c++23 -O2 -Wall -Wextra -Wpedantic -Wundef -Werror \
 *     -Wno-missing-field-initializers -Wno-unused-parameter -Wno-sign-compare \
 *     -Icommon -Iclient/scenes -Iserver/driver -isystem external \
 *     tests/test_spacewarp_flow_receiver.cpp client/scenes/spacewarp_flow_receiver.cpp \
 *     common/spacewarp_flow_codec.cpp common/smp.cpp common/crypto.cpp \
 *     -lz -lcrypto -pthread -o /tmp/test_spacewarp_flow_receiver
 *   /tmp/test_spacewarp_flow_receiver
 */

#include "spacewarp_flow_codec.h"
#include "spacewarp_flow_receiver.h"
#include "spacewarp_sharding.h"
#include "wivrn_packets.h"
#include "wivrn_serialization.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

using namespace wivrn;
using namespace std::chrono_literals;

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
using shard_t = to_headset::spacewarp_flow_shard;

shard_t clone_via_wire(const shard_t & s)
{
	serialization_packet p;
	p.serialize(s);
	std::vector<uint8_t> bytes;
	for (const auto & sp: static_cast<std::vector<std::span<uint8_t>> &>(p))
		bytes.insert(bytes.end(), sp.begin(), sp.end());
	std::shared_ptr<uint8_t[]> memory(new uint8_t[bytes.size()]);
	std::memcpy(memory.get(), bytes.data(), bytes.size());
	deserialization_packet dp(memory, std::span<uint8_t>(memory.get(), bytes.size()));
	auto out = dp.deserialize<shard_t>();
	CHECK(dp.empty());
	return out;
}

std::vector<shard_t> roundtrip_shards(uint64_t frame_idx,
                                      uint64_t prev_idx,
                                      uint16_t gw,
                                      uint16_t gh,
                                      const std::vector<int8_t> & raw,
                                      spacewarp_flow_compression comp = spacewarp_flow_compression::delta_deflate,
                                      size_t max_payload = shard_t::max_payload_size)
{
	spacewarp_flow_codec codec;
	std::vector<uint8_t> compressed;
	CHECK(codec.encode(raw, comp, compressed));
	encoded_flow_frame ef{
	        .frame_idx = frame_idx,
	        .header = {
	                .prev_frame_idx = prev_idx,
	                .width = gw,
	                .height = gh,
	                .luma_width = 320,
	                .luma_height = 320,
	                .ndc_step = {0.5f / 320.f, 0.5f / 320.f},
	                .uncompressed_size = uint32_t(raw.size()),
	                .compression = comp,
	                .flags = 0,
	        },
	        .compressed_payload = compressed,
	};
	std::vector<shard_t> out;
	const size_t n = spacewarp_emit_flow_shards(ef, max_payload, [&](shard_t && s) {
		out.push_back(clone_via_wire(s));
	});
	CHECK(n > 0 and out.size() == n);
	return out;
}

std::vector<int8_t> make_pattern(uint16_t gw, uint16_t gh, int8_t seed)
{
	std::vector<int8_t> raw(size_t(gw) * gh * 4u);
	for (size_t i = 0; i < raw.size(); ++i)
		raw[i] = int8_t((int(i * 13 + seed * 7) % 251) - 125);
	return raw;
}

void test_inline_all()
{
	spacewarp_flow_receiver rx(spacewarp_flow_receiver::threading::inline_decode);
	const auto raw = make_pattern(80, 80, 1);

	// Multi-shard out-of-order + duplicate
	auto shards = roundtrip_shards(100, 99, 80, 80, raw, spacewarp_flow_compression::none);
	CHECK(shards.size() >= 4);
	// Send duplicate of shard 2 after reversing order
	auto dup_wire = clone_via_wire(shards[2]);
	for (int i = int(shards.size()) - 1; i >= 0; --i)
	{
		rx.push_shard(std::move(shards[i]));
		if (i == int(shards.size()) - 1)
			rx.push_shard(std::move(dup_wire));
	}
	auto f = rx.lookup(100);
	CHECK(f and f->frame_idx == 100 and f->prev_frame_idx == 99 and f->data == raw);
	CHECK(rx.get_stats().shards_duplicate == 1);
	CHECK(rx.active(500ms));

	// Invalid shards: zero total, bad idx, missing header on shard 0, extra header on shard 1
	rx.push_shard(shard_t{.frame_idx = 101, .shard_idx = 0, .total_shards = 0});
	rx.push_shard(shard_t{.frame_idx = 101, .shard_idx = 2, .total_shards = 2});
	rx.push_shard(shard_t{.frame_idx = 101, .shard_idx = 0, .total_shards = 1, .header = std::nullopt});
	rx.push_shard(shard_t{.frame_idx = 101, .shard_idx = 1, .total_shards = 2, .header = shard_t::header_t{}});
	CHECK(rx.get_stats().shards_invalid == 4);

	// total_shards mismatch in an open assembly slot
	auto mismatch_s = roundtrip_shards(102, 101, 40, 40, make_pattern(40, 40, 2), spacewarp_flow_compression::none);
	CHECK(mismatch_s.size() >= 2);
	rx.push_shard(std::move(mismatch_s[0]));
	shard_t bad_total{.frame_idx = 102, .shard_idx = 1, .total_shards = uint16_t(mismatch_s.size() + 1)};
	rx.push_shard(std::move(bad_total));
	CHECK(rx.get_stats().shards_invalid == 5);

	// Bad header values rejected on decode: bad ndc_step (NaN), oversized uncompressed_size, corrupted deflate
	auto make_bad_header_shard = [&](uint64_t fid, shard_t::header_t h, std::vector<uint8_t> payload) {
		return shard_t{
		        .frame_idx = fid,
		        .shard_idx = 0,
		        .total_shards = 1,
		        .header = h,
		        .payload = payload,
		        .data = {},
		};
	};
	std::vector<uint8_t> dummy{0x01, 0x02, 0x03};
	rx.push_shard(make_bad_header_shard(103, {.prev_frame_idx = 102, .width = 16, .height = 16, .luma_width = 32, .luma_height = 32, .ndc_step = {NAN, 0.01f}, .uncompressed_size = 16 * 16 * 4, .compression = spacewarp_flow_compression::none}, dummy));
	rx.push_shard(make_bad_header_shard(104, {.prev_frame_idx = 103, .width = 512, .height = 512, .luma_width = 32, .luma_height = 32, .ndc_step = {0.01f, 0.01f}, .uncompressed_size = 512u * 512u * 4u + 4u, .compression = spacewarp_flow_compression::none}, dummy));
	rx.push_shard(make_bad_header_shard(105, {.prev_frame_idx = 104, .width = 16, .height = 16, .luma_width = 32, .luma_height = 32, .ndc_step = {0.01f, 0.01f}, .uncompressed_size = 16 * 16 * 4, .compression = spacewarp_flow_compression::delta_deflate}, dummy));
	CHECK(rx.get_stats().frames_failed == 3);

	// Evict incomplete assembly slot when > assembly_slot_count arrive concurrently
	const uint64_t base_id = 200;
	for (uint64_t k = 0; k < spacewarp_flow_receiver::assembly_slot_count + 1; ++k)
	{
		auto s = roundtrip_shards(base_id + k, base_id + k - 1, 40, 40, make_pattern(40, 40, int8_t(k)), spacewarp_flow_compression::none);
		CHECK(s.size() >= 2);
		rx.push_shard(std::move(s[0]));
	}
	CHECK(rx.get_stats().frames_evicted >= 1);

	// Stale frame dropped
	auto stale = roundtrip_shards(base_id, base_id - 1, 16, 16, make_pattern(16, 16, 3));
	rx.push_shard(std::move(stale[0]));
	CHECK(rx.get_stats().shards_stale >= 1);

	// Late arrival tracking: record missed BEFORE decode (match + mismatch) and AFTER decode (race window)
	const auto t_query = std::chrono::steady_clock::now() - 5ms;
	rx.record_missed_query(210, 209, t_query);
	rx.record_missed_query(211, 200, t_query); // wrong expected prev
	for (auto & s: roundtrip_shards(210, 209, 16, 16, make_pattern(16, 16, 4)))
		rx.push_shard(std::move(s));
	for (auto & s: roundtrip_shards(211, 210, 16, 16, make_pattern(16, 16, 5)))
		rx.push_shard(std::move(s));
	// Already decoded -> record_missed_query after decode
	rx.record_missed_query(211, 210, t_query);
	auto st = rx.get_stats();
	CHECK(st.frames_late_match == 2 and st.frames_late_mismatch == 1);
	auto late = rx.take_late_samples();
	CHECK(late.size() == 3 and late[0] >= 4000);
	CHECK(rx.take_late_samples().empty());

	// Stream restart on backward jump > reset_backward_jump
	for (auto & s: roundtrip_shards(2000, 1999, 16, 16, make_pattern(16, 16, 6)))
		rx.push_shard(std::move(s));
	CHECK(rx.lookup(2000) != nullptr);
	for (auto & s: roundtrip_shards(5, 4, 16, 16, make_pattern(16, 16, 7)))
		rx.push_shard(std::move(s));
	CHECK(rx.lookup(5) != nullptr);

	// Explicit reset clears ring & missed entries
	rx.reset();
	CHECK(rx.lookup(5) == nullptr);
	std::printf("[PASS] flow_receiver inline_decode tests\n");
}

void test_worker_mode()
{
	spacewarp_flow_receiver rx(spacewarp_flow_receiver::threading::worker);
	const auto raw = make_pattern(160, 160, 9);
	const auto t_q = std::chrono::steady_clock::now();
	rx.record_missed_query(50, 49, t_q);

	for (auto & s: roundtrip_shards(50, 49, 160, 160, raw))
		rx.push_shard(std::move(s));
	rx.flush();

	auto f = rx.lookup(50);
	CHECK(f and f->frame_idx == 50 and f->prev_frame_idx == 49 and f->data == raw);
	CHECK(rx.get_stats().frames_decoded == 1);
	CHECK(rx.get_stats().frames_late_match == 1);
	CHECK(rx.get_stats().compressed_bytes == f->compressed_bytes);
	std::printf("[PASS] flow_receiver worker mode tests\n");
}
} // namespace

int main()
{
	test_inline_all();
	test_worker_mode();
	std::printf("ALL spacewarp flow receiver tests PASSED\n");
	return 0;
}
