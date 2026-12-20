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

#include "flow_sender.h"

#include "depth_capture.h"
#include "util/u_logging.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <format>

namespace wivrn
{
namespace
{
float env_float(const char * name, float def)
{
	const char * v = std::getenv(name);
	return v and *v ? float(std::atof(v)) : def;
}

int64_t now_ns()
{
	return std::chrono::steady_clock::now().time_since_epoch().count();
}

// FFX zeroes the flow for frame_index <= 5 after a reset
constexpr uint32_t ffx_warmup_frames = 6;
// How long the residual waits for the depth of its frame (normally already there)
constexpr auto depth_wait = std::chrono::milliseconds(20);
} // namespace

flow_sender::flow_sender(send_fn send) :
        send(std::move(send))
{
	params.dead_zone_px = std::max(env_float("WIVRN_FLOW_DEAD_ZONE_PX", params.dead_zone_px), 0.0f);
	params.step_px = std::clamp(env_float("WIVRN_FLOW_STEP_PX", params.step_px), 0.25f, 16.0f);
	params.min_depth_m = std::max(env_float("WIVRN_FLOW_MIN_DEPTH_M", params.min_depth_m), 0.0f);
	params.min_neighbours = std::clamp(int(env_float("WIVRN_FLOW_MIN_NEIGHBOURS", float(params.min_neighbours))), 0, 8);
	max_bytes = size_t(std::clamp(env_float("WIVRN_FLOW_MAX_KB", 160), 1.0f, 170.0f) * 1024);
	send_enabled = env_float("WIVRN_FLOW_SEND", 1) != 0;
	overlay_mask = env_float("WIVRN_FLOW_OVERLAY_MASK", 1) != 0;
	params.verify = residual_flow::verify_luma();
	params.verify_ratio = std::clamp(env_float("WIVRN_FLOW_VERIFY_RATIO", params.verify_ratio), 0.05f, 1.0f);
	params.verify_gain = std::max(env_float("WIVRN_FLOW_VERIFY_GAIN", params.verify_gain), 0.0f);
	params.overlay_margin = std::clamp(int(env_float("WIVRN_FLOW_OVERLAY_MARGIN", float(params.overlay_margin))), 0, 8);

	U_LOG_I("flow_residual: dead zone %.2fpx, step %.2fpx, min depth %.2fm, min neighbours %d, budget %zu B/frame, send %s",
	        params.dead_zone_px,
	        params.step_px,
	        params.min_depth_m,
	        params.min_neighbours,
	        max_bytes,
	        send_enabled ? "on" : "off");
	U_LOG_I("flow_residual: overlay mask %s, margin %d cells", overlay_mask ? "on" : "off", params.overlay_margin);
	U_LOG_I("flow_residual: verification against the images %s (SAD ratio %.2f, gain %.1f grey levels)",
	        params.verify ? "on" : "off",
	        params.verify_ratio,
	        params.verify_gain);
}

void flow_sender::on_depth(const encoded_depth_frame & f)
{
	if (not active)
		return;
	auto d = std::make_shared<flow_depth_frame>();
	d->frame_idx = f.frame_idx;
	d->valid = f.width > 0 and f.height > 0 and f.codes.size() == size_t(f.width) * f.height * 2;
	if (d->valid)
	{
		d->width = f.width;
		d->height = f.height;
		d->near_z = f.near_z;
		d->far_z = f.far_z;
		d->format = f.depth_format;
		d->precision_bits = f.precision_bits;
		d->codes.assign(f.codes.begin(), f.codes.end());
	}
	depth_cache.push(std::move(d));
}

void flow_sender::reset()
{
	depth_cache.clear();
}

void flow_sender::on_result(const residual_flow::result & res)
{
	if (st.results == 0)
		st.start_ns = now_ns();
	++st.results;

	const bool scene_change = ((res.scd_history[0] | res.scd_history[1]) & 0xf) != 0;
	const char * skipped = nullptr;
	if (res.frames_since_reset < ffx_warmup_frames or res.prev_frame_idx == 0)
	{
		++st.warmup;
		skipped = "warmup";
	}
	else if (scene_change)
	{
		++st.scene_change;
		skipped = "scene change";
	}
	else
	{
		const auto depth = depth_cache.wait(res.frame_idx, depth_wait);
		if (not depth or not depth->valid)
		{
			++st.no_depth;
			skipped = depth ? "depth marker (no depth for this frame)" : "depth missing";
		}
		else
		{
			const int64_t t0 = now_ns();
			flow_residual_input in{
			        .luma_width = res.luma_width,
			        .luma_height = res.luma_height,
			        .grid_width = res.width,
			        .grid_height = res.height,
			        .flow = res.flow,
			        .projection = res.projection,
			        .cur_pose = res.pose,
			        .prev_pose = res.prev_pose,
			        .cur_fov = res.fov,
			        .prev_fov = res.prev_fov,
			        .depth = depth.get(),
			        .overlays = overlay_mask ? std::span<const flow_overlay>(res.overlays) : std::span<const flow_overlay>(),
			        .cur_luma = res.cur_luma,
			        .prev_luma = res.prev_luma,
			        .luma_mip_width = res.luma_mip_width,
			        .luma_mip_height = res.luma_mip_height,
			        .luma_shift = residual_flow::dump_mip,
			};
			flow_residual_stats rs;
			if (not compute_flow_residual(in, params, raw, rs))
			{
				++st.no_depth;
				skipped = "unusable depth";
			}
			else
			{
				st.nonzero += double(rs.nonzero) / std::max<size_t>(rs.cells, 1);
				st.overlay_cells += rs.overlay;
				st.verified += rs.verified;
				st.unverified += rs.unverified;
				st.cells += rs.cells;
				st.mean_px += rs.nonzero ? rs.sum_abs_px / rs.nonzero : 0;

				if (res.dumped and not residual_flow::dump_dir().empty())
				{
					residual_flow::write_npy(residual_flow::dump_dir() / std::format("residual_{:08}_prev_{:08}.npy", res.frame_idx, res.prev_frame_idx),
					                         "|i1",
					                         {2, res.height, res.width, 2},
					                         raw.data(),
					                         raw.size());
					// Depth used for this residual, with its decode parameters
					const auto stem = std::format("{:08}_prev_{:08}", res.frame_idx, res.prev_frame_idx);
					residual_flow::write_npy(residual_flow::dump_dir() / ("depth_" + stem + ".npy"),
					                         "<u2",
					                         {2, depth->height, depth->width},
					                         depth->codes.data(),
					                         depth->codes.size() * sizeof(uint16_t));
					if (FILE * f = std::fopen((residual_flow::dump_dir() / ("depth_" + stem + ".txt")).c_str(), "w"))
					{
						std::fprintf(f, "format %d bits %d near %g %g far %g %g\n", int(depth->format), int(depth->precision_bits), depth->near_z[0], depth->near_z[1], depth->far_z[0], depth->far_z[1]);
						std::fclose(f);
					}
					// Views used for the camera motion: one line per (frame, eye), "cur"/"prev"
					// eye, quaternion xyzw, position xyz, fov left right up down (radians)
					if (FILE * f = std::fopen((residual_flow::dump_dir() / ("views_" + stem + ".txt")).c_str(), "w"))
					{
						for (int which = 0; which < 2; ++which)
							for (int e = 0; e < 2; ++e)
							{
								const flow_pose & q = which == 0 ? res.pose[e] : res.prev_pose[e];
								const flow_fov & v = which == 0 ? res.fov[e] : res.prev_fov[e];
								std::fprintf(f,
								             "%s %d %.9f %.9f %.9f %.9f %.6f %.6f %.6f %.6f %.6f %.6f %.6f\n",
								             which == 0 ? "cur" : "prev",
								             e,
								             q.orientation[0],
								             q.orientation[1],
								             q.orientation[2],
								             q.orientation[3],
								             q.position[0],
								             q.position[1],
								             q.position[2],
								             v.left,
								             v.right,
								             v.up,
								             v.down);
							}
						std::fclose(f);
					}
				}

				// Over budget: coarser quantisation for this frame (the header carries the step)
				// rather than dropping it, the frames with the most motion need it most
				double step_px = params.step_px;
				bool encoded = rs.nonzero != 0 and codec.encode(raw, spacewarp_flow_compression::delta_deflate, compressed);
				for (int k = 0; encoded and compressed.size() > max_bytes and k < 3; ++k)
				{
					for (auto & q: raw)
						q = int8_t(q >= 0 ? (q + 1) / 2 : -((-q + 1) / 2));
					step_px *= 2;
					encoded = codec.encode(raw, spacewarp_flow_compression::delta_deflate, compressed);
					if (k == 0)
						++st.coarser;
				}

				if (rs.nonzero == 0)
					++st.empty;
				else if (not encoded)
					U_LOG_W("flow_residual: compression failed");
				else if (compressed.size() > max_bytes)
				{
					++st.over_budget;
					st.max_bytes = std::max(st.max_bytes, compressed.size());
				}
				else
				{
					st.bytes += compressed.size();
					st.max_bytes = std::max(st.max_bytes, compressed.size());
					if (send_enabled and send)
					{
						encoded_flow_frame frame{
						        .frame_idx = res.frame_idx,
						        .header = {
						                .prev_frame_idx = res.prev_frame_idx,
						                .width = uint16_t(res.width),
						                .height = uint16_t(res.height),
						                .luma_width = uint16_t(res.luma_width),
						                .luma_height = uint16_t(res.luma_height),
						                .ndc_step = {
						                        float(step_px * 2.0 / res.luma_width),
						                        float(step_px * 2.0 / res.luma_height),
						                },
						                .uncompressed_size = uint32_t(raw.size()),
						                .compression = spacewarp_flow_compression::delta_deflate,
						                .flags = 0,
						        },
						        .compressed_payload = compressed,
						};
						send(frame);
					}
					++st.sent;
				}
			}
			const double us = (now_ns() - t0) / 1e3;
			st.cpu_us += us;
			st.max_cpu_us = std::max(st.max_cpu_us, us);
		}
	}

	if (res.dumped)
	{
		if (skipped)
			U_LOG_I("flow_residual: dumped frame %lu has no residual: %s", (unsigned long)res.frame_idx, skipped);
		else
			U_LOG_I("flow_residual: dumped frame %lu residual %zu bytes compressed", (unsigned long)res.frame_idx, compressed.size());
	}

	if (now_ns() - st.start_ns > 2'000'000'000)
		log_stats();
}

void flow_sender::log_stats()
{
	const uint32_t computed = st.sent + st.empty + st.over_budget;
	U_LOG_I("flow_residual: results=%u sent=%u empty=%u over_budget=%u warmup=%u scd=%u no_depth=%u | nonzero=%.2f%% mean|r|=%.1fpx bytes avg=%zu max=%zu cpu=%.0fus (max %.0f)",
	        st.results,
	        st.sent,
	        st.empty,
	        st.over_budget,
	        st.warmup,
	        st.scene_change,
	        st.no_depth,
	        computed ? 100 * st.nonzero / computed : 0.0,
	        computed ? st.mean_px / computed : 0.0,
	        st.sent ? st.bytes / st.sent : 0,
	        st.max_bytes,
	        computed ? st.cpu_us / computed : 0.0,
	        st.max_cpu_us);
	if (st.verified or st.unverified)
		U_LOG_I("flow_residual: verification kept %.1f%% of %zu checked cells", 100.0 * st.verified / (st.verified + st.unverified), st.verified + st.unverified);
	if (st.coarser)
		U_LOG_I("flow_residual: %zu frames sent with a coarser step to fit %zu B", st.coarser, max_bytes);
	if (st.overlay_cells)
		U_LOG_I("flow_residual: %.1f%% of the cells covered by overlay layers (no residual)", 100.0 * st.overlay_cells / std::max<size_t>(st.cells, 1));
	st = {};
}

} // namespace wivrn
