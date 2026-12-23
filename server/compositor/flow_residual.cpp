// SPDX-License-Identifier: GPL-3.0-or-later
#include "flow_residual.h"
#include <Eigen/Geometry>
#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace wivrn::flow
{
namespace
{
Eigen::Isometry3d transform(const XrPosef & pose)
{
	const auto & q = pose.orientation;
	const auto & t = pose.position;
	return Eigen::Translation3d(t.x, t.y, t.z) * Eigen::Quaterniond(q.w, q.x, q.y, q.z).normalized();
}

bool valid_pose(const XrPosef & p)
{
	const auto & q = p.orientation;
	return std::abs(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w - 1.f) < 0.05f &&
	       std::isfinite(p.position.x) && std::isfinite(p.position.y) && std::isfinite(p.position.z);
}

struct frustum
{
	float left, top, width, height;
	explicit frustum(XrFovf f) :
	        left(std::tan(f.angleLeft)), top(std::tan(f.angleUp)), width(std::tan(f.angleRight) - left), height(std::tan(f.angleDown) - top) {}
	bool valid() const
	{
		return width > 0 && height < 0 && std::isfinite(width) && std::isfinite(height);
	}
};
} // namespace

bool matches(const frame & cur, const frame & prev, const depth & d)
{
	if (d.id != cur.id || cur.id <= prev.id || cur.epoch != prev.epoch ||
	    cur.squashed != prev.squashed || cur.alpha != prev.alpha ||
	    (d.flags & spacewarp_flag_discontinuity) ||
	    (d.reference ? *d.reference != prev.id || cur.id - prev.id > 2 : cur.id - prev.id != 1) ||
	    !d.width || !d.height || d.codes.size() != 2u * d.width * d.height ||
	    d.precision < spacewarp_min_precision_bits || d.precision > spacewarp_max_precision_bits || !valid_pose(d.delta))
		return false;
	for (int e = 0; e < 2; ++e)
		if (!(d.near_z[e] > 0 && d.far_z[e] > d.near_z[e] && std::isfinite(d.far_z[e])) ||
		    !valid_pose(cur.pose[e]) || !valid_pose(prev.pose[e]) ||
		    !frustum(cur.fov[e]).valid() || !frustum(prev.fov[e]).valid())
			return false;
	return true;
}

template <int size>
static void analyze_eye(const frame & cur, const frame & prev, const depth & d, int eye, std::span<const float> prediction, std::span<sample> output, bool uncertainty)
{
	constexpr int pixels = size * size;
	// Same transform order as stream_spacewarp::record. The depth producer
	// has already applied the IPD scale to both clip planes and app_delta.
	const Eigen::Matrix4f m = (transform(prev.pose[eye]).inverse() * transform(d.delta) * transform(cur.pose[eye])).matrix().cast<float>();
	const frustum a(cur.fov[eye]), b(prev.fov[eye]);
	const float zn = d.near_z[eye], zf = d.far_z[eye];
	const float log_scale = std::log2(zf / zn);
	// Match headset defaults (D32, depth scale 1, minimum 10 cm).
	const float far_limit = std::max(zf, 2.f * std::clamp(zn, 0.02f, 10.f));
	const float near_limit = std::clamp(zn, 0.1f, 10.f);
	// Precompute the decoded depth for the common 10/12-bit codes. Use
	// the direct path at higher precision rather than thrashing the L1 cache.
	auto decode = [&](uint16_t code) {
		const float q = spacewarp_expand_to_unorm16(code, d.precision) / 65535.f;
		const float z = d.format == spacewarp_depth_format::d16_log_depth ? zn * std::exp2(q * log_scale) : zn * zf / std::max(zf - q * (zf - zn), 1e-6f);
		return std::min(std::max(z, near_limit), far_limit);
	};
	std::array<float, 4096> depth_lut;
	const bool lookup = d.precision <= 12;
	const unsigned mask = (1u << d.precision) - 1;
	if (lookup)
		for (unsigned code = 0; code <= mask; ++code)
			depth_lut[code] = decode(code);

	// Split rotated view rays into a constant row term and a column
	// term. Translation is applied only after multiplying by depth.
	std::array<Eigen::Vector4f, size> column;
	std::array<int, size> texel;
	for (int x = 0; x < size; ++x)
	{
		column[x] = m.col(0) * (a.left + (x + 0.5f) / size * a.width);
		texel[x] = (2 * x + 1) * d.width / (2 * size);
	}
	const float inv_width = 1.f / b.width, inv_height = 1.f / b.height;
	for (int y = 0; y < size; ++y)
	{
		const int row = (eye * d.height + (2 * y + 1) * d.height / (2 * size)) * d.width;
		const float v = (y + 0.5f) / size;
		const Eigen::Vector4f row_ray = m.col(1) * (a.top + v * a.height) - m.col(2);
		for (int x = 0; x < size; ++x)
		{
			const int i = y * size + x;
			const float u = (x + 0.5f) / size;
			auto & s = output[i];
			s = {};
			const float dx = prediction[i], dy = prediction[pixels + i];
			const float l0 = prediction[2 * pixels + i], l1 = prediction[3 * pixels + i];
			const float raw_scale = prediction[4 * pixels + i];
			if (!std::isfinite(dx) || !std::isfinite(dy) || !std::isfinite(l0) || !std::isfinite(l1) ||
			    !std::isfinite(raw_scale) || !std::isfinite(prediction[5 * pixels + i]))
				continue;
			if (uncertainty)
			{
				// spring-S bounds the second log scale to [0,0].
				const float weight = 1.f / (1.f + std::exp(std::clamp(l1 - l0, -80.f, 80.f)));
				s.uncertainty = std::log1p(weight * std::expm1(std::clamp(raw_scale, 0.f, 10.f)));
			}
			s.total = {-2.f * dx / size, -2.f * dy / size};
			const auto code = d.codes[row + texel[x]];
			const float dist = lookup ? depth_lut[code & mask] : decode(code);
			const Eigen::Vector4f p = (column[x] + row_ray) * dist + m.col(3);
			if (!(-p.z() > 1e-4f))
				continue;
			const float inv_z = -1.f / p.z();
			const float pu = (p.x() * inv_z - b.left) * inv_width;
			const float pv = (p.y() * inv_z - b.top) * inv_height;
			s.camera = {2 * (u - pu), 2 * (v - pv)};
			if (x + dx < 0 || x + dx > size - 1 || y + dy < 0 || y + dy > size - 1 ||
			    !std::isfinite(pu) || !std::isfinite(pv))
				continue;
			s.residual = {s.total.x - s.camera.x, s.total.y - s.camera.y};
			s.status = decision::stationary;
		}
	}
}
void analyze(const frame & cur, const frame & prev, const depth & d, int eye, std::span<const float> prediction, std::span<sample> output, bool uncertainty)
{
	if (prediction.size() != output.size() * 6 || (eye != 0 && eye != 1))
		throw std::invalid_argument("invalid flow prediction");
	switch (output.size())
	{
		case 256 * 256:
			return analyze_eye<256>(cur, prev, d, eye, prediction, output, uncertainty);
		case 320 * 320:
			return analyze_eye<320>(cur, prev, d, eye, prediction, output, uncertainty);
		case 384 * 384:
			return analyze_eye<384>(cur, prev, d, eye, prediction, output, uncertainty);
		default:
			throw std::invalid_argument("unsupported flow dimensions");
	}
}

template <int size>
static counts filter_eye(std::span<sample> samples, std::span<const float> current, std::span<const float> previous, const filter_params & params)
{
	constexpr int pixels = size * size;
	constexpr float half = size * 0.5f;
	const float dz_min_ndc = 2.f * std::max(0.f, params.dead_zone_px) / size;
	const float rel_dz = std::max(0.f, params.rel_dead_zone);
	const bool check_unc = params.max_uncertainty > 0.f;
	counts result;
	for (int i = 0; i < pixels; ++i)
	{
		auto & s = samples[i];
		if (!s.valid())
			continue;
		++result.valid;
		const auto r = s.residual;
		const float dz_rel_ndc = rel_dz > 0.f ? rel_dz * std::hypot(s.camera.x, s.camera.y) : 0.f;
		const float dz_ndc = std::max(dz_min_ndc, dz_rel_ndc);
		if (r.x * r.x + r.y * r.y <= dz_ndc * dz_ndc)
		{
			s.status = decision::stationary;
			continue;
		}
		++result.moving;
		s.status = decision::keep;
		if (!params.enabled)
			continue;

		if (check_unc && s.uncertainty > params.max_uncertainty)
		{
			s.status = decision::uncertain;
			++result.uncertain;
			continue;
		}

		// Conservative gates in sRGB byte units. Check texture on a cross
		// spanning five texels, then compare the two previous-frame matches.
		const int x = i % size, y = i / size;
		if (x < 2 || y < 2 || x >= size - 2 || y >= size - 2)
		{
			s.status = decision::mismatch;
			++result.mismatch;
			continue;
		}
		const auto * g = current.data() + pixels + i;
		const float lo = std::min({g[0], g[-2], g[2], g[-2 * size], g[2 * size]});
		const float hi = std::max({g[0], g[-2], g[2], g[-2 * size], g[2 * size]});
		if (hi - lo < 8.f)
		{
			s.status = decision::flat;
			++result.flat;
			continue;
		}
		auto error = [&](vector2 mv) {
			const float u = x - half * mv.x, v = y - half * mv.y;
			if (!(u >= 0 && u < size - 1 && v >= 0 && v < size - 1))
				return -1.f;
			const int j = int(v) * size + int(u);
			const float fx = u - int(u), fy = v - int(v);
			float sad = 0;
			for (int c = 0; c < 3; ++c)
			{
				const auto * p = previous.data() + j + c * pixels;
				const float a = p[0] + fx * (p[1] - p[0]);
				const float b = p[size] + fx * (p[size + 1] - p[size]);
				sad += std::abs(current[i + c * pixels] - (a + fy * (b - a)));
			}
			return sad;
		};
		const float total = error(s.total);
		// Require two in-bounds matches. Mean absolute RGB error must be
		// at most 20 levels and improve on the camera prediction by at least 2.
		if (total < 0 || total > 60.f || total + 6.f > error(s.camera))
		{
			s.status = decision::mismatch;
			++result.mismatch;
		}
	}
	return result;
}

counts filter(std::span<sample> samples, std::span<const float> current, std::span<const float> previous, const filter_params & params)
{
	if (current.size() != samples.size() * 3 || previous.size() != current.size())
		throw std::invalid_argument("invalid flow RGB");
	switch (samples.size())
	{
		case 256 * 256:
			return filter_eye<256>(samples, current, previous, params);
		case 320 * 320:
			return filter_eye<320>(samples, current, previous, params);
		case 384 * 384:
			return filter_eye<384>(samples, current, previous, params);
		default:
			throw std::invalid_argument("unsupported flow dimensions");
	}
}

counts filter(std::span<sample> samples, std::span<const float> current, std::span<const float> previous, bool enabled)
{
	return filter(samples, current, previous, filter_params{.enabled = enabled, .dead_zone_px = 0.5f, .rel_dead_zone = 0.0f, .max_uncertainty = 0.0f});
}

quantize_result quantize_residual(std::span<const sample> stereo_samples, int size, const quantize_params & params, std::vector<int8_t> & out)
{
	if ((params.grid_div != 1 && params.grid_div != 2) || size <= 0 || (size % params.grid_div) != 0 ||
	    stereo_samples.size() != static_cast<size_t>(2) * size * size ||
	    !(params.step_px > 0.f && std::isfinite(params.step_px)))
		throw std::invalid_argument("invalid quantize_residual parameters");

	const int div = params.grid_div;
	const int gw = size / div;
	const int gh = gw;
	const int eye_pixels = size * size;
	const uint32_t total_cells = static_cast<uint32_t>(2 * gw * gh);
	const float ndc_to_px = 0.5f * static_cast<float>(size);

	quantize_result res{};
	res.width = static_cast<uint16_t>(gw);
	res.height = static_cast<uint16_t>(gh);
	res.step_px = params.step_px;
	res.total_cells = total_cells;

	thread_local std::vector<float> cells;
	cells.resize(static_cast<size_t>(total_cells) * 2);

	float max_abs_comp = 0.f;
	for (int e = 0; e < 2; ++e)
	{
		const sample * src = stereo_samples.data() + e * eye_pixels;
		float * dst = cells.data() + static_cast<size_t>(e) * gw * gh * 2;
		for (int gy = 0; gy < gh; ++gy)
		{
			for (int gx = 0; gx < gw; ++gx)
			{
				float sx = 0.f, sy = 0.f;
				int n = 0;
				if (div == 1)
				{
					const auto & s = src[gy * size + gx];
					if (s.status == decision::keep && std::isfinite(s.residual.x) && std::isfinite(s.residual.y))
					{
						sx = s.residual.x * ndc_to_px;
						sy = s.residual.y * ndc_to_px;
						n = 1;
					}
				}
				else
				{
					for (int dy = 0; dy < 2; ++dy)
					{
						const int row = (gy * 2 + dy) * size + gx * 2;
						for (int dx = 0; dx < 2; ++dx)
						{
							const auto & s = src[row + dx];
							if (s.status == decision::keep && std::isfinite(s.residual.x) && std::isfinite(s.residual.y))
							{
								sx += s.residual.x * ndc_to_px;
								sy += s.residual.y * ndc_to_px;
								++n;
							}
						}
					}
					if (n > 1)
					{
						const float inv = 1.f / static_cast<float>(n);
						sx *= inv;
						sy *= inv;
					}
				}
				const size_t idx = (static_cast<size_t>(gy) * gw + gx) * 2;
				dst[idx] = sx;
				dst[idx + 1] = sy;
				if (n > 0)
					max_abs_comp = std::max({max_abs_comp, std::abs(sx), std::abs(sy)});
			}
		}
	}

	if (max_abs_comp == 0.f)
		return res;

	float step = params.step_px;
	for (int k = 0; k < 3 && max_abs_comp > 127.f * step; ++k)
		step *= 2.f;
	res.step_px = step;
	res.max_abs_px = max_abs_comp;

	out.resize(cells.size());
	const float inv_step = 1.f / step;
	double mag_sum = 0.0;
	for (size_t i = 0; i < cells.size(); i += 2)
	{
		const int8_t qx = static_cast<int8_t>(std::clamp<long>(std::lround(cells[i] * inv_step), -127L, 127L));
		const int8_t qy = static_cast<int8_t>(std::clamp<long>(std::lround(cells[i + 1] * inv_step), -127L, 127L));
		out[i] = qx;
		out[i + 1] = qy;
		if (qx != 0 || qy != 0)
		{
			++res.nonzero_cells;
			mag_sum += std::hypot(double(qx) * step, double(qy) * step);
		}
	}
	if (res.nonzero_cells > 0)
		res.mean_nonzero_px = static_cast<float>(mag_sum / res.nonzero_cells);
	return res;
}

namespace
{
struct bin_accum
{
	std::vector<float> cam, tot, res, ratio, perp;
	void add(float cam_len, float tot_len, float res_len, float scale_ratio, float perp_len)
	{
		cam.push_back(cam_len);
		tot.push_back(tot_len);
		res.push_back(res_len);
		ratio.push_back(scale_ratio);
		perp.push_back(perp_len);
	}
	static float median(std::vector<float> & v)
	{
		if (v.empty())
			return 0.f;
		const size_t mid = v.size() / 2;
		std::nth_element(v.begin(), v.begin() + mid, v.end());
		return v[mid];
	}
	turn_bin finish()
	{
		if (cam.empty())
			return {};
		return {
		        .count = static_cast<unsigned>(cam.size()),
		        .median_camera_px = median(cam),
		        .median_total_px = median(tot),
		        .median_residual_px = median(res),
		        .median_scale_ratio = median(ratio),
		        .median_perp_px = median(perp),
		};
	}
};
} // namespace

turn_metrics summarize_turn(std::span<const sample> samples, int size)
{
	if (size <= 0 || samples.size() != static_cast<size_t>(size) * static_cast<size_t>(size))
		throw std::invalid_argument("invalid flow turn summary dimensions");
	turn_metrics out{};
	bin_accum over3;
	std::array<bin_accum, 4> bins;
	const float scale = 0.5f * static_cast<float>(size);
	for (const auto & s: samples)
	{
		if (!s.valid())
			continue;
		++out.valid_count;
		const float cx = s.camera.x * scale, cy = s.camera.y * scale;
		const float tx = s.total.x * scale, ty = s.total.y * scale;
		const float rx = s.residual.x * scale, ry = s.residual.y * scale;
		const float cam_sq = cx * cx + cy * cy;
		const float cam_len = std::sqrt(cam_sq);
		if (cam_len < 1.f)
			continue;
		const float tot_len = std::hypot(tx, ty);
		const float res_len = std::hypot(rx, ry);
		const float ratio = (tx * cx + ty * cy) / cam_sq;
		const float px = tx - ratio * cx, py = ty - ratio * cy;
		const float perp_len = std::hypot(px, py);

		int b = 3;
		if (cam_len < 3.f)
			b = 0;
		else if (cam_len < 8.f)
			b = 1;
		else if (cam_len < 16.f)
			b = 2;
		bins[b].add(cam_len, tot_len, res_len, ratio, perp_len);

		if (cam_len > 3.f)
		{
			++out.cam_gt_3px;
			over3.add(cam_len, tot_len, res_len, ratio, perp_len);
			const float cos_rc = res_len > 0.f ? (rx * cx + ry * cy) / (res_len * cam_len) : 0.f;
			const bool opposite = cos_rc < -0.8f;
			if (res_len > 0.5f)
			{
				++out.raw_moving_3px;
				if (opposite)
					++out.raw_opposite_3px;
			}
			if (s.status == decision::keep)
			{
				++out.kept_moving_3px;
				if (opposite)
					++out.kept_opposite_3px;
			}
		}
	}
	out.over_3px = over3.finish();
	for (size_t i = 0; i < bins.size(); ++i)
		out.bins[i] = bins[i].finish();
	return out;
}
} // namespace wivrn::flow
