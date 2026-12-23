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

#include "spacewarp_flow_codec.h"

#include <cstring>
#include <limits>
#include <zlib.h>

namespace wivrn
{

struct spacewarp_flow_codec::impl
{
	z_stream deflate_stream{};
	bool deflate_initialized = false;
	std::vector<int8_t> scratch;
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
			if (deflateInit2(&deflate_stream, Z_BEST_SPEED, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK)
				return false;
			deflate_initialized = true;
			return true;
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
			return true;
		}
		return inflateReset(&inflate_stream) == Z_OK;
	}
};

spacewarp_flow_codec::spacewarp_flow_codec() :
        state(std::make_unique<impl>())
{}

spacewarp_flow_codec::~spacewarp_flow_codec() = default;

bool spacewarp_flow_codec::encode(std::span<const int8_t> raw, spacewarp_flow_compression compression, std::vector<uint8_t> & out)
{
	if (raw.size() > spacewarp_flow_max_uncompressed_size or raw.size() > std::numeric_limits<uInt>::max())
		return false;

	switch (compression)
	{
		case spacewarp_flow_compression::none:
			out.resize(raw.size());
			if (not raw.empty())
				std::memcpy(out.data(), raw.data(), raw.size());
			return true;

		case spacewarp_flow_compression::delta_deflate: {
			// Rows are not known here: delta over the whole stream with stride 2 (x, y). Rows of
			// zeros stay zeros, constant regions become zeros.
			auto & s = *state;
			s.scratch.resize(raw.size());
			int8_t px = 0, py = 0;
			for (size_t i = 0; i + 1 < raw.size(); i += 2)
			{
				s.scratch[i] = int8_t(raw[i] - px);
				s.scratch[i + 1] = int8_t(raw[i + 1] - py);
				px = raw[i];
				py = raw[i + 1];
			}
			if (raw.size() % 2)
				s.scratch.back() = raw.back();
			return encode_deflate(s.scratch, out);
		}

		case spacewarp_flow_compression::deflate:
			return encode_deflate(raw, out);
	}
	return false;
}

bool spacewarp_flow_codec::encode_deflate(std::span<const int8_t> raw, std::vector<uint8_t> & out)
{
	auto & s = *state;
	if (not s.ensure_deflate())
		return false;
	uint8_t dummy = 0;
	out.resize(deflateBound(&s.deflate_stream, raw.size()));
	s.deflate_stream.next_in = raw.empty() ? &dummy : reinterpret_cast<Bytef *>(const_cast<int8_t *>(raw.data()));
	s.deflate_stream.avail_in = static_cast<uInt>(raw.size());
	s.deflate_stream.next_out = out.data();
	s.deflate_stream.avail_out = static_cast<uInt>(out.size());
	if (deflate(&s.deflate_stream, Z_FINISH) != Z_STREAM_END)
		return false;
	out.resize(s.deflate_stream.total_out);
	return true;
}

bool spacewarp_flow_codec::decode(std::span<const uint8_t> compressed,
                                  spacewarp_flow_compression compression,
                                  size_t expected_size,
                                  std::vector<int8_t> & out)
{
	if (expected_size > spacewarp_flow_max_uncompressed_size or
	    expected_size > std::numeric_limits<uInt>::max() or
	    compressed.size() > std::numeric_limits<uInt>::max() or
	    (expected_size > 0 and compressed.empty()))
		return false;
	out.resize(expected_size);

	switch (compression)
	{
		case spacewarp_flow_compression::none:
			if (compressed.size() != expected_size)
				return false;
			if (expected_size)
				std::memcpy(out.data(), compressed.data(), expected_size);
			return true;

		case spacewarp_flow_compression::deflate:
		case spacewarp_flow_compression::delta_deflate: {
			auto & s = *state;
			if (not s.ensure_inflate())
				return false;
			uint8_t dummy_in = 0;
			uint8_t dummy_out = 0;
			s.inflate_stream.next_in = compressed.empty() ? &dummy_in : const_cast<Bytef *>(compressed.data());
			s.inflate_stream.avail_in = static_cast<uInt>(compressed.size());
			s.inflate_stream.next_out = expected_size ? reinterpret_cast<Bytef *>(out.data()) : &dummy_out;
			s.inflate_stream.avail_out = expected_size ? static_cast<uInt>(out.size()) : 1u;
			const int ret = inflate(&s.inflate_stream, Z_FINISH);
			if (ret != Z_STREAM_END or s.inflate_stream.total_out != expected_size or s.inflate_stream.avail_in != 0)
				return false;
			if (compression == spacewarp_flow_compression::delta_deflate)
			{
				int8_t px = 0, py = 0;
				for (size_t i = 0; i + 1 < out.size(); i += 2)
				{
					px = out[i] = int8_t(out[i] + px);
					py = out[i + 1] = int8_t(out[i + 1] + py);
				}
			}
			return true;
		}
	}
	return false;
}

} // namespace wivrn
