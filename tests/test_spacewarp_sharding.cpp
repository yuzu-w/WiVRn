/*
 * WiVRn VR streaming - SpaceWarp protocol & server sharding unit tests
 *
 * Build & run (see docs/spacewarp/06-stage2-protocol-and-server-wiring.md):
 *   g++ -std=c++23 -O2 -Wall -Wextra -Wpedantic -Wundef -Werror \
 *     -Wno-missing-field-initializers -Wno-unused-parameter -Wno-sign-compare \
 *     -Icommon -Iserver/driver -isystem external \
 *     tests/test_spacewarp_sharding.cpp common/smp.cpp common/crypto.cpp -lcrypto \
 *     -o /tmp/test_spacewarp_sharding
 *   /tmp/test_spacewarp_sharding
 */

#include "protocol_version.h"
#include "spacewarp_sharding.h"
#include "wivrn_packets.h"
#include "wivrn_serialization.h"

#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <numeric>
#include <random>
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

// Mirror of wivrn::encoded_depth_frame (server/compositor/depth_capture.h), which pulls Vulkan headers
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
	std::array<std::optional<XrPosef>, 2> hands{};
	std::vector<shard_t::overlay_t> overlays;
	std::span<const uint8_t> compressed_payload;
};

// Flattens a serialization_packet into one contiguous buffer (what the socket would write)
std::vector<uint8_t> flatten(serialization_packet & p)
{
	std::vector<uint8_t> out;
	for (const auto & span: static_cast<std::vector<std::span<uint8_t>> &>(p))
		out.insert(out.end(), span.begin(), span.end());
	return out;
}

template <typename T>
std::vector<uint8_t> serialize(const T & value)
{
	serialization_packet p;
	p.serialize(value);
	return flatten(p);
}

template <typename T>
T deserialize(const std::vector<uint8_t> & bytes)
{
	std::shared_ptr<uint8_t[]> memory(new uint8_t[bytes.size()]);
	std::memcpy(memory.get(), bytes.data(), bytes.size());
	deserialization_packet p(memory, std::span<uint8_t>(memory.get(), bytes.size()));
	T value = p.deserialize<T>();
	CHECK(p.empty());
	return value;
}

// Size of the UDP datagram as written by typed_socket<UDP>::send + UDP::send_raw:
// 8 byte AES-CTR IV counter + 1 byte variant index + serialized packet
size_t udp_datagram_size(const shard_t & shard)
{
	serialization_packet p;
	uint8_t index = 0; // value irrelevant for size
	p.serialize(index);
	p.serialize(shard);
	return sizeof(uint64_t) + flatten(p).size();
}

from_headset::headset_info_packet make_headset_info()
{
	from_headset::headset_info_packet info{};
	info.render_eye_width = 2064;
	info.render_eye_height = 2208;
	info.stream_eye_width = 1800;
	info.stream_eye_height = 1920;
	info.available_refresh_rates = {72.f, 90.f, 120.f};
	info.settings.fps_divider = 2;
	info.settings.preferred_refresh_rate = 90.f;
	info.hand_tracking = true;
	info.system_name = "Meta Quest 3";
	info.language = "en";
	info.country = "US";
	return info;
}

void test_headset_info_roundtrip()
{
	// space_warp unset
	{
		auto info = make_headset_info();
		auto back = deserialize<from_headset::headset_info_packet>(serialize(info));
		CHECK(not back.space_warp.has_value());
		CHECK(back.system_name == info.system_name);
		CHECK(back.settings.fps_divider == 2);
		CHECK(back.language == "en");
	}

	// space_warp set
	{
		auto info = make_headset_info();
		info.space_warp = from_headset::headset_info_packet::space_warp_description{.width = 1032, .height = 1104};
		auto bytes = serialize(info);
		auto back = deserialize<from_headset::headset_info_packet>(bytes);
		CHECK(back.space_warp.has_value());
		CHECK(back.space_warp->width == 1032);
		CHECK(back.space_warp->height == 1104);
		CHECK(back.space_warp == info.space_warp);
		CHECK(back.system_name == info.system_name);
		CHECK(back.country == "US");

		// Set vs unset differ by exactly optional tag payload (2 x uint16_t)
		auto info_unset = make_headset_info();
		CHECK(bytes.size() == serialize(info_unset).size() + 4);
	}

	// Through the from_headset::packets variant, as the connection does
	{
		auto info = make_headset_info();
		info.space_warp = from_headset::headset_info_packet::space_warp_description{.width = 512, .height = 512};
		from_headset::packets pkt = info;
		auto back = deserialize<from_headset::packets>(serialize(pkt));
		CHECK(std::holds_alternative<from_headset::headset_info_packet>(back));
		CHECK(std::get<from_headset::headset_info_packet>(back).space_warp == info.space_warp);
	}
	std::printf("[PASS] headset_info_packet space_warp round-trip (set/unset/variant)\n");
}

void test_shard_roundtrip_and_wire_size()
{
	std::vector<uint8_t> payload(shard_t::max_payload_size);
	std::iota(payload.begin(), payload.end(), uint8_t(7));

	shard_t shard{
	        .frame_idx = 0x0123'4567'89ab'cdefull,
	        .shard_idx = 0,
	        .total_shards = 3,
	        .header = shard_t::header_t{
	                .width = 384,
	                .height = 384,
	                .near_z = {0.05f, 0.06f},
	                .far_z = {1000.f, 900.f},
	                .uncompressed_size = 4u * 384 * 384,
	                .depth_format = spacewarp_depth_format::d16_log_depth,
	                .compression = spacewarp_compression::zlib_med_bs,
	                .precision_bits = 12,
	                .flags = spacewarp_flag_infinite_far,
	        },
	        .payload = payload,
	        .data = {},
	};

	// header_t without app_delta, hands, overlays:
	// 28 base + 1 app_delta tag + 2 hands tags + 2 overlays len = 33 bytes
	CHECK(serialized_size(*shard.header) == 33);
	CHECK(spacewarp_header_wire_size(*shard.header) == serialized_size(*shard.header));

	// header_t with app_delta: 33 + 36 = 69 bytes
	shard.header->app_delta = shard_t::app_delta_t{
	        .prev_frame_idx = 0x0123'4567'89ab'cde0ull,
	        .pose = {
	                .orientation = {0.0f, 0.0f, 0.0f, 1.0f},
	                .position = {0.1f, -0.02f, 0.3f},
	        },
	};
	CHECK(serialized_size(*shard.header) == 69);
	CHECK(spacewarp_header_wire_size(*shard.header) == serialized_size(*shard.header));

	const size_t wire = udp_datagram_size(shard);
	std::printf("       shard 0 UDP datagram at max_payload_size=%zu (with app_delta): %zu bytes\n", shard_t::max_payload_size, wire);
	CHECK(wire <= 1412);
	CHECK(wire < 2048); // UDP::receive_raw() slot

	// Check exact wire size & dynamic shard-0 MTU cap with app_delta + 2 hands + max_overlays (16)
	{
		std::vector<uint8_t> full_payload(4000, 0x5a);
		fake_encoded_depth_frame heavy{
		        .frame_idx = 4242,
		        .width = 384,
		        .height = 384,
		        .uncompressed_size = 4u * 384 * 384,
		        .app_delta = shard.header->app_delta,
		        .hands = {
		                XrPosef{.orientation = {0, 0, 0, 1}, .position = {-0.2f, -0.1f, -0.4f}},
		                XrPosef{.orientation = {0, 0, 0, 1}, .position = {0.2f, -0.1f, -0.4f}},
		        },
		        .compressed_payload = full_payload,
		};
		for (size_t k = 0; k < shard_t::max_overlays + 2; ++k) // extra entries must be capped to max_overlays
		{
			heavy.overlays.push_back(shard_t::overlay_t{
			        .kind = (k % 2 == 0) ? shard_t::overlay_t::kind_t::quad : shard_t::overlay_t::kind_t::cylinder,
			        .flags = shard_t::overlay_t::flag_eye_left | shard_t::overlay_t::flag_eye_right,
			        .pose = {.orientation = {0, 0, 0, 1}, .position = {0.0f, 1.5f, -1.5f}},
			        .params = (k % 2 == 0) ? std::array<float, 3>{1.2f, 0.8f, 0.0f} : std::array<float, 3>{2.0f, 1.0f, 1.6f},
			});
		}

		std::vector<uint8_t> recombined;
		size_t max_heavy_dgram = 0;
		const size_t n_heavy = spacewarp_emit_shards(heavy, shard_t::max_payload_size, [&](shard_t && s) {
			if (s.shard_idx == 0)
			{
				CHECK(s.header.has_value());
				CHECK(s.header->overlays.size() == shard_t::max_overlays);
				CHECK(spacewarp_header_wire_size(*s.header) == serialized_size(*s.header));
			}
			const size_t dgram = udp_datagram_size(s);
			max_heavy_dgram = std::max(max_heavy_dgram, dgram);
			CHECK(dgram <= shard_t::max_udp_datagram_size);
			auto back_s = deserialize<shard_t>(serialize(s));
			recombined.insert(recombined.end(), back_s.payload.begin(), back_s.payload.end());
			if (back_s.shard_idx == 0)
			{
				CHECK(back_s.header->hands[0].has_value());
				CHECK(back_s.header->hands[1].has_value());
				CHECK(back_s.header->overlays.size() == shard_t::max_overlays);
			}
		});
		CHECK(n_heavy >= 3);
		CHECK(recombined == full_payload);
		std::printf("       heavy shard 0 (app_delta + 2 hands + %zu overlays): %zu shards, max datagram %zu <= 1412 B\n",
		            shard_t::max_overlays,
		            n_heavy,
		            max_heavy_dgram);
	}

	auto back = deserialize<shard_t>(serialize(shard));
	CHECK(back.frame_idx == shard.frame_idx);
	CHECK(back.shard_idx == 0);
	CHECK(back.total_shards == 3);
	CHECK(back.header.has_value());
	CHECK(back.header->width == 384 and back.header->height == 384);
	CHECK(back.header->near_z == shard.header->near_z);
	CHECK(back.header->far_z == shard.header->far_z);
	CHECK(back.header->uncompressed_size == 4u * 384 * 384);
	CHECK(back.header->depth_format == spacewarp_depth_format::d16_log_depth);
	CHECK(back.header->compression == spacewarp_compression::zlib_med_bs);
	CHECK(back.header->precision_bits == 12);
	CHECK(back.header->flags == spacewarp_flag_infinite_far);
	CHECK(back.header->app_delta.has_value());
	CHECK(back.header->app_delta->prev_frame_idx == 0x0123'4567'89ab'cde0ull);
	CHECK(back.header->app_delta->pose.position.x == 0.1f);
	CHECK(back.header->app_delta->pose.orientation.w == 1.0f);
	CHECK(back.payload.size() == payload.size());
	CHECK(std::equal(back.payload.begin(), back.payload.end(), payload.begin()));
	CHECK(back.data.c != nullptr); // zero-copy buffer retained

	// Non-first shard: no header
	shard.shard_idx = 1;
	shard.header.reset();
	CHECK(udp_datagram_size(shard) < wire);
	auto back1 = deserialize<shard_t>(serialize(shard));
	CHECK(not back1.header.has_value());
	CHECK(back1.shard_idx == 1);

	// Through the to_headset::packets variant
	to_headset::packets pkt = shard;
	auto backv = deserialize<to_headset::packets>(serialize(pkt));
	CHECK(std::holds_alternative<shard_t>(backv));
	CHECK(std::get<shard_t>(backv).payload.size() == payload.size());

	std::printf("[PASS] spacewarp_data_shard round-trip, worst-case datagram %zu <= 1412 bytes\n", wire);
}

// Shards a payload, serializes each shard over the "wire", reassembles like the client would
void check_split_and_recombine(size_t size, std::mt19937 & rng)
{
	std::vector<uint8_t> payload(size);
	for (auto & b: payload)
		b = static_cast<uint8_t>(rng());

	fake_encoded_depth_frame f{
	        .frame_idx = 1000 + size,
	        .width = 384,
	        .height = 384,
	        .uncompressed_size = 4u * 384 * 384,
	        .compressed_payload = payload,
	};

	std::vector<std::vector<uint8_t>> wire_shards;
	size_t max_datagram = 0;
	const size_t n = spacewarp_emit_shards(f, shard_t::max_payload_size, [&](shard_t && s) {
		max_datagram = std::max(max_datagram, udp_datagram_size(s));
		wire_shards.push_back(serialize(s));
	});

	const size_t expected = (size + shard_t::max_payload_size - 1) / shard_t::max_payload_size;
	CHECK(n == expected);
	CHECK(wire_shards.size() == expected);
	CHECK(max_datagram <= 1412);

	// Reassemble out of order
	std::vector<shard_t> received;
	for (auto & bytes: wire_shards)
		received.push_back(deserialize<shard_t>(bytes));
	std::shuffle(received.begin(), received.end(), rng);

	std::vector<std::optional<shard_t>> slots;
	for (auto & s: received)
	{
		CHECK(s.frame_idx == f.frame_idx);
		CHECK(s.total_shards == expected);
		CHECK(s.shard_idx < s.total_shards);
		CHECK(s.header.has_value() == (s.shard_idx == 0));
		CHECK(s.payload.size() <= shard_t::max_payload_size);
		CHECK(s.payload.size() > 0);
		if (s.shard_idx + 1 < s.total_shards)
			CHECK(s.payload.size() == shard_t::max_payload_size);
		slots.resize(s.total_shards);
		CHECK(not slots[s.shard_idx]);
		slots[s.shard_idx] = std::move(s);
	}

	std::vector<uint8_t> recombined;
	for (auto & s: slots)
	{
		CHECK(s.has_value());
		recombined.insert(recombined.end(), s->payload.begin(), s->payload.end());
	}
	CHECK(recombined == payload);
	CHECK(slots[0]->header->uncompressed_size == f.uncompressed_size);
	CHECK(slots[0]->header->width == 384);

	std::printf("       size %6zu -> %3zu shards, max datagram %4zu B, recombined OK\n", size, n, max_datagram);
}

void test_split_and_recombine()
{
	std::mt19937 rng(42);
	for (size_t size: {size_t(1), shard_t::max_payload_size, shard_t::max_payload_size + 1, size_t(12000), size_t(50000)})
		check_split_and_recombine(size, rng);

	// TCP only: one shard regardless of size
	{
		std::vector<uint8_t> payload(50000, 3);
		fake_encoded_depth_frame f{.width = 64, .height = 64, .uncompressed_size = 4u * 64 * 64, .compressed_payload = payload};
		std::vector<shard_t> out;
		CHECK(spacewarp_emit_shards(f, std::numeric_limits<uint32_t>::max(), [&](shard_t && s) { out.push_back(std::move(s)); }) == 1);
		CHECK(out.size() == 1 and out[0].total_shards == 1 and out[0].payload.size() == 50000);
	}

	// Overflow guard: more than max_shards * max_payload_size is rejected
	{
		std::vector<uint8_t> payload(size_t(shard_t::max_shards) * shard_t::max_payload_size + 1, 1);
		fake_encoded_depth_frame f{.width = 1024, .height = 1024, .uncompressed_size = 4u * 1024 * 1024, .compressed_payload = payload};
		size_t sent = 0;
		CHECK(spacewarp_emit_shards(f, shard_t::max_payload_size, [&](shard_t &&) { ++sent; }) == 0);
		CHECK(sent == 0);

		// Exactly max_shards is fine
		payload.pop_back();
		f.compressed_payload = payload;
		CHECK(spacewarp_emit_shards(f, shard_t::max_payload_size, [&](shard_t && s) { CHECK(s.total_shards == shard_t::max_shards); ++sent; }) == shard_t::max_shards);
		CHECK(sent == shard_t::max_shards);
	}

	// Empty payload without discontinuity flag is rejected
	{
		fake_encoded_depth_frame f{.width = 64, .height = 64, .uncompressed_size = 4u * 64 * 64, .compressed_payload = {}};
		CHECK(spacewarp_emit_shards(f, shard_t::max_payload_size, [](shard_t &&) { CHECK(false); }) == 0);
	}

	CHECK(spacewarp_shard_count(0, 1320) == 1);
	CHECK(spacewarp_shard_count(1320, 1320) == 1);
	CHECK(spacewarp_shard_count(1321, 1320) == 2);
	CHECK(spacewarp_shard_count(1320 * 256, 1320) == 256);
	CHECK(spacewarp_shard_count(1320 * 256 + 1, 1320) == 0);

	std::printf("[PASS] multi-shard split & recombination (1, 1320, 1321, 12000, 50000 B), TCP single shard, overflow guard\n");
}

void test_discontinuity_only()
{
	// What depth_capture::sender_loop emits for discontinuity_only slots
	fake_encoded_depth_frame f{
	        .frame_idx = 77,
	        .width = 0,
	        .height = 0,
	        .uncompressed_size = 0,
	        .compression = spacewarp_compression::none,
	        .flags = spacewarp_flag_discontinuity | spacewarp_flag_external_src,
	        .compressed_payload = {},
	};

	std::vector<shard_t> out;
	CHECK(spacewarp_emit_shards(f, shard_t::max_payload_size, [&](shard_t && s) {
		      out.push_back(deserialize<shard_t>(serialize(s)));
	      }) == 1);
	CHECK(out.size() == 1);
	const auto & s = out[0];
	CHECK(s.frame_idx == 77);
	CHECK(s.total_shards == 1);
	CHECK(s.shard_idx == 0);
	CHECK(s.header.has_value());
	CHECK(s.header->uncompressed_size == 0);
	CHECK(s.header->flags & spacewarp_flag_discontinuity);
	CHECK(s.header->flags & spacewarp_flag_external_src);
	CHECK(s.payload.empty());

	// Uncompressed size is forced to 0 even if the producer filled it
	f.uncompressed_size = 1234;
	out.clear();
	spacewarp_emit_shards(f, shard_t::max_payload_size, [&](shard_t && s) { out.push_back(std::move(s)); });
	CHECK(out.size() == 1 and out[0].header->uncompressed_size == 0);

	shard_t marker = out[0];
	std::printf("[PASS] discontinuity-only shard (total=1, idx=0, uncompressed_size=0, empty payload, %zu B datagram)\n", udp_datagram_size(marker));
}

void test_dim_clamp()
{
	CHECK(not spacewarp_clamp_dims(0, 100));
	CHECK(not spacewarp_clamp_dims(100, 0));
	auto d = spacewarp_clamp_dims(1, 1);
	CHECK(d and d->width == 64 and d->height == 64);
	d = spacewarp_clamp_dims(4000, 3001);
	CHECK(d and d->width == 1024 and d->height == 1024);
	d = spacewarp_clamp_dims(515, 383);
	CHECK(d and d->width == 514 and d->height == 382);
	std::printf("[PASS] headset recommended dimension validation & clamping\n");
}

} // namespace

int main()
{
	std::printf("protocol_version = 0x%016" PRIx64 " (revision %d)\n", protocol_version, protocol_revision);
	test_headset_info_roundtrip();
	test_shard_roundtrip_and_wire_size();
	test_split_and_recombine();
	test_discontinuity_only();
	test_dim_clamp();
	std::printf("ALL spacewarp sharding tests PASSED\n");
	return 0;
}
