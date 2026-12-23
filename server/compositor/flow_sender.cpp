// SPDX-License-Identifier: GPL-3.0-or-later
#include "flow_sender.h"
#include "util/u_logging.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>

namespace wivrn::flow
{
namespace
{
float env_float(const char * name, float def)
{
	const char * v = std::getenv(name);
	if (!v || !*v)
		return def;
	char * end = nullptr;
	const float parsed = std::strtof(v, &end);
	return (end != v && std::isfinite(parsed)) ? parsed : def;
}

int env_int(const char * name, int def)
{
	const char * v = std::getenv(name);
	if (!v || !*v)
		return def;
	char * end = nullptr;
	const long parsed = std::strtol(v, &end, 10);
	return end != v ? static_cast<int>(parsed) : def;
}

void log_tx_stats(const char * prefix, const sender::stats & s, double elapsed_s)
{
	const double mbps = (elapsed_s > 0.0) ? (double(s.total_bytes) * 8.0 / elapsed_s / 1e6) : 0.0;
	const double avg_b = s.sent ? double(s.total_bytes) / double(s.sent) : 0.0;
	const double avg_nz = s.sent ? s.nonzero_pct_sum / double(s.sent) : 0.0;
	const uint64_t enc_count = s.sent + s.over_budget + s.encode_failed;
	const double avg_enc_ms = enc_count ? s.encode_ms_sum / double(enc_count) : 0.0;
	U_LOG_I("%s: sent=%lu empty=%lu timeout=%lu over_budget=%lu coarser=%lu enc_fail=%lu nonzero=%.2f%% avg_B=%.0f max_B=%zu mbps=%.2f enc_ms=%.2f",
	        prefix,
	        s.sent, s.empty, s.timed_out, s.over_budget, s.coarser, s.encode_failed,
	        avg_nz, avg_b, s.max_bytes, mbps, avg_enc_ms);
}
} // namespace

sender::sender()
{
	enabled_ = env_int("WIVRN_FLOW_SEND", 0) != 0;
	const int div = env_int("WIVRN_FLOW_GRID_DIV", 2);
	qparams_.grid_div = (div == 1) ? 1 : 2;
	qparams_.step_px = std::clamp(env_float("WIVRN_FLOW_STEP_PX", 0.25f), 0.125f, 8.0f);
	max_bytes_ = static_cast<size_t>(std::clamp(env_float("WIVRN_FLOW_MAX_KB", 64.0f), 4.0f, 168.0f) * 1024.0f);
	max_age_ms_ = std::max(0.0f, env_float("WIVRN_FLOW_MAX_AGE_MS", 40.0f));
	window_.enabled = total_.enabled = enabled_;
}

void sender::set_sink(flow_sink_fn sink)
{
	std::lock_guard lock(sink_mutex_);
	sink_ = std::move(sink);
}

bool sender::submit(uint64_t frame_idx, uint64_t prev_frame_idx, int model_size, std::span<const sample> stereo_samples, float age_ms)
{
	if (!enabled_)
		return false;

	auto add_counter = [&](auto member) {
		std::lock_guard lock(stats_mutex_);
		++(window_.*member);
		++(total_.*member);
	};

	add_counter(&stats::frames_in);

	if (max_age_ms_ > 0.f && age_ms > max_age_ms_)
	{
		add_counter(&stats::timed_out);
		return false;
	}

	const auto t0 = std::chrono::steady_clock::now();
	auto qr = quantize_residual(stereo_samples, model_size, qparams_, raw_);
	if (qr.nonzero_cells == 0)
	{
		add_counter(&stats::empty);
		return false;
	}

	double step_px = qr.step_px;
	bool coarsened = false;
	bool encoded = codec_.encode(raw_, spacewarp_flow_compression::delta_deflate, compressed_);
	for (int k = 0; encoded && compressed_.size() > max_bytes_ && k < 3; ++k)
	{
		coarsened = true;
		uint32_t nz = 0;
		for (auto & q: raw_)
		{
			q = static_cast<int8_t>(q / 2);
			if (q != 0)
				++nz;
		}
		if (nz == 0)
		{
			add_counter(&stats::empty);
			return false;
		}
		step_px *= 2.0;
		encoded = codec_.encode(raw_, spacewarp_flow_compression::delta_deflate, compressed_);
	}

	const double enc_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
	if (!encoded)
	{
		std::lock_guard lock(stats_mutex_);
		++window_.encode_failed;
		++total_.encode_failed;
		if (coarsened)
		{
			++window_.coarser;
			++total_.coarser;
		}
		window_.encode_ms_sum += enc_ms;
		total_.encode_ms_sum += enc_ms;
		return false;
	}

	if (compressed_.size() > max_bytes_)
	{
		std::lock_guard lock(stats_mutex_);
		++window_.over_budget;
		++total_.over_budget;
		if (coarsened)
		{
			++window_.coarser;
			++total_.coarser;
		}
		window_.max_bytes = std::max(window_.max_bytes, compressed_.size());
		total_.max_bytes = std::max(total_.max_bytes, compressed_.size());
		window_.encode_ms_sum += enc_ms;
		total_.encode_ms_sum += enc_ms;
		return false;
	}

	uint32_t final_nz = 0;
	for (size_t i = 0; i + 1 < raw_.size(); i += 2)
		if (raw_[i] != 0 || raw_[i + 1] != 0)
			++final_nz;
	const double nonzero_pct = 100.0 * double(final_nz) / std::max<uint32_t>(1, qr.total_cells);

	const float ndc_step = static_cast<float>(step_px * 2.0 / model_size);
	encoded_flow_frame pkt{
	        .frame_idx = frame_idx,
	        .header = {
	                .prev_frame_idx = prev_frame_idx,
	                .width = qr.width,
	                .height = qr.height,
	                .luma_width = static_cast<uint16_t>(model_size),
	                .luma_height = static_cast<uint16_t>(model_size),
	                .ndc_step = {ndc_step, ndc_step},
	                .uncompressed_size = static_cast<uint32_t>(raw_.size()),
	                .compression = spacewarp_flow_compression::delta_deflate,
	                .flags = 0,
	        },
	        .compressed_payload = compressed_,
	};

	const size_t wire_bytes = compressed_.size();
	bool delivered = false;
	{
		std::lock_guard lock(sink_mutex_);
		if (sink_)
		{
			sink_(pkt);
			delivered = true;
		}
	}

	{
		std::lock_guard lock(stats_mutex_);
		auto update = [&](stats & s) {
			if (delivered)
			{
				++s.sent;
				s.total_bytes += wire_bytes;
				s.max_bytes = std::max(s.max_bytes, wire_bytes);
				s.nonzero_pct_sum += nonzero_pct;
			}
			if (coarsened)
				++s.coarser;
			s.encode_ms_sum += enc_ms;
		};
		update(window_);
		update(total_);
	}
	return delivered;
}

sender::stats sender::get_stats() const
{
	std::lock_guard lock(stats_mutex_);
	return total_;
}

void sender::log_window(double elapsed_s)
{
	if (!enabled_)
		return;
	stats snap;
	{
		std::lock_guard lock(stats_mutex_);
		snap = window_;
		window_ = {};
		window_.enabled = enabled_;
	}
	log_tx_stats("SpaceWarp flow tx", snap, elapsed_s);
}

void sender::log_summary(double elapsed_s) const
{
	if (!enabled_)
		return;
	stats snap;
	{
		std::lock_guard lock(stats_mutex_);
		snap = total_;
	}
	if (snap.frames_in == 0 && snap.sent == 0)
		return;
	log_tx_stats("SpaceWarp flow tx summary", snap, elapsed_s);
}

} // namespace wivrn::flow
