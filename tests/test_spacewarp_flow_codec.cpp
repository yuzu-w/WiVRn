/*
 * WiVRn VR streaming - Stage 2B residual flow codec unit tests
 *
 * Build & run:
 *   g++ -std=c++23 -O2 -Wall -Wextra -Wpedantic -Wundef -Werror \
 *     -Wno-missing-field-initializers -Wno-unused-parameter -Wno-sign-compare \
 *     -Icommon tests/test_spacewarp_flow_codec.cpp common/spacewarp_flow_codec.cpp \
 *     -lz -o /tmp/test_spacewarp_flow_codec
 *   /tmp/test_spacewarp_flow_codec
 */

#include "spacewarp_flow_codec.h"

#include <cstdio>
#include <cstdlib>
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
void roundtrip(spacewarp_flow_codec & codec, const std::vector<int8_t> & raw, spacewarp_flow_compression comp, std::vector<uint8_t> & encoded)
{
	std::vector<int8_t> decoded;
	CHECK(codec.encode(raw, comp, encoded));
	CHECK(codec.decode(encoded, comp, raw.size(), decoded));
	CHECK(decoded == raw);
}

std::vector<int8_t> make_sparse(int side, std::mt19937 & rng)
{
	const size_t cells = size_t(side) * side * 2u;
	std::vector<int8_t> raw(cells * 2u, 0);
	std::uniform_int_distribution<int> pct(0, 99);
	std::uniform_int_distribution<int> val(-30, 30);
	for (size_t i = 0; i < cells; ++i)
	{
		if (pct(rng) == 0)
		{
			raw[2 * i] = int8_t(val(rng));
			raw[2 * i + 1] = int8_t(val(rng));
		}
	}
	return raw;
}
} // namespace

int main()
{
	spacewarp_flow_codec codec;
	std::mt19937 rng(42);
	std::vector<uint8_t> enc;

	// Empty payload.
	for (auto c: {spacewarp_flow_compression::none, spacewarp_flow_compression::deflate, spacewarp_flow_compression::delta_deflate})
		roundtrip(codec, {}, c, enc);

	// All-zero, constant, sparse 1% at 160x160 and 320x320, full random [-127, 127].
	std::vector<int8_t> zeros(160 * 160 * 4, 0);
	std::vector<int8_t> constant(160 * 160 * 4);
	for (size_t i = 0; i < constant.size(); i += 2)
	{
		constant[i] = 17;
		constant[i + 1] = -9;
	}
	auto sparse160 = make_sparse(160, rng);
	auto sparse320 = make_sparse(320, rng);
	std::vector<int8_t> random_full(160 * 160 * 4);
	std::uniform_int_distribution<int> full_val(-127, 127);
	for (auto & v: random_full)
		v = int8_t(full_val(rng));

	for (auto c: {spacewarp_flow_compression::none, spacewarp_flow_compression::deflate, spacewarp_flow_compression::delta_deflate})
	{
		roundtrip(codec, zeros, c, enc);
		roundtrip(codec, constant, c, enc);
		roundtrip(codec, sparse160, c, enc);
		roundtrip(codec, sparse320, c, enc);
		roundtrip(codec, random_full, c, enc);
	}

	CHECK(codec.encode(sparse160, spacewarp_flow_compression::delta_deflate, enc));
	std::printf("[INFO] sparse 160x160 (1%% moving): %zu -> %zu bytes (%.2fx)\n",
	            sparse160.size(), enc.size(), double(sparse160.size()) / enc.size());
	CHECK(enc.size() < sparse160.size() / 4);

	CHECK(codec.encode(sparse320, spacewarp_flow_compression::delta_deflate, enc));
	std::printf("[INFO] sparse 320x320 (1%% moving): %zu -> %zu bytes (%.2fx)\n",
	            sparse320.size(), enc.size(), double(sparse320.size()) / enc.size());
	CHECK(enc.size() < sparse320.size() / 4);

	// Rejection checks: oversized expected, truncated, trailing garbage, corrupted, empty for non-zero expected.
	std::vector<int8_t> decoded;
	CHECK(not codec.decode(enc, spacewarp_flow_compression::delta_deflate, spacewarp_flow_max_uncompressed_size + 4, decoded));
	CHECK(not codec.decode({}, spacewarp_flow_compression::delta_deflate, 16, decoded));
	CHECK(not codec.decode({}, spacewarp_flow_compression::deflate, 16, decoded));
	CHECK(not codec.decode({}, spacewarp_flow_compression::none, 16, decoded));

	auto truncated = enc;
	truncated.resize(enc.size() / 2);
	CHECK(not codec.decode(truncated, spacewarp_flow_compression::delta_deflate, sparse320.size(), decoded));

	auto trailing = enc;
	trailing.push_back(0xAA);
	CHECK(not codec.decode(trailing, spacewarp_flow_compression::delta_deflate, sparse320.size(), decoded));

	// Corrupt raw deflate header (must fail) and middle byte (must fail or differ).
	auto bad_hdr = enc;
	bad_hdr[0] = 0xFF;
	CHECK(not codec.decode(bad_hdr, spacewarp_flow_compression::delta_deflate, sparse320.size(), decoded));
	auto corrupted = enc;
	corrupted[corrupted.size() / 2] ^= 0xFF;
	CHECK(not codec.decode(corrupted, spacewarp_flow_compression::delta_deflate, sparse320.size(), decoded) or decoded != sparse320);

	// Wrong expected size (shorter and longer than actual).
	CHECK(not codec.decode(enc, spacewarp_flow_compression::delta_deflate, sparse320.size() - 2, decoded));
	CHECK(not codec.decode(enc, spacewarp_flow_compression::delta_deflate, sparse320.size() + 2, decoded));

	// Oversized encode rejected.
	std::vector<int8_t> huge(spacewarp_flow_max_uncompressed_size + 4, 0);
	CHECK(not codec.encode(huge, spacewarp_flow_compression::none, enc));

	std::printf("ALL spacewarp flow codec tests PASSED\n");
	return 0;
}
