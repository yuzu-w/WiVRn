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

#include "flow_residual.h"

#include <algorithm>
#include <cmath>

namespace wivrn
{

void flow_depth_cache::push(std::shared_ptr<const flow_depth_frame> frame)
{
	if (not frame)
		return;
	{
		std::lock_guard lock(mutex);
		frames.push_back(std::move(frame));
		while (frames.size() > capacity)
			frames.pop_front();
	}
	cv.notify_all();
}

std::shared_ptr<const flow_depth_frame> flow_depth_cache::wait(uint64_t frame_idx, std::chrono::steady_clock::duration timeout)
{
	std::unique_lock lock(mutex);
	std::shared_ptr<const flow_depth_frame> found;
	auto ready = [&] {
		for (const auto & f: frames)
		{
			if (f->frame_idx == frame_idx)
			{
				found = f;
				return true;
			}
		}
		// A newer frame already arrived: this one will not
		return not frames.empty() and frames.back()->frame_idx > frame_idx;
	};
	cv.wait_for(lock, timeout, ready);
	return found;
}

void flow_depth_cache::clear()
{
	std::lock_guard lock(mutex);
	frames.clear();
}

namespace
{
struct mat3
{
	double m[3][3];
};

mat3 rotation(const std::array<double, 4> & q)
{
	const double x = q[0], y = q[1], z = q[2], w = q[3];
	return {{
	        {1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)},
	        {2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)},
	        {2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)},
	}};
}

std::array<double, 4> conjugate(const std::array<double, 4> & q)
{
	return {-q[0], -q[1], -q[2], q[3]};
}

std::array<double, 4> mul(const std::array<double, 4> & a, const std::array<double, 4> & b)
{
	return {
	        a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1],
	        a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0],
	        a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3],
	        a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2],
	};
}

std::array<double, 4> normalized(std::array<double, 4> q)
{
	const double n = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
	if (n > 0)
		for (auto & c: q)
			c /= n;
	return q;
}

// prev_view_from_cur_view and the x/y/w rows of the previous projection, as in
// stream_spacewarp.cpp (identity app space delta) and spacewarp_projection_matrix()
struct camera_transform
{
	double r[3][3];
	double t[3];
	double ax, bx, ay, by; // clip_x = ax * x + bx * z, clip_y = ay * y + by * z, w = -z
	double tan_l, tan_r, tan_u, tan_d;

	camera_transform(const flow_pose & cur_pose, const flow_pose & prev_pose, const flow_fov & cur_fov, const flow_fov & prev_fov)
	{
		const auto q_prev_inv = conjugate(normalized(prev_pose.orientation));
		const auto q_rel = mul(q_prev_inv, normalized(cur_pose.orientation));
		const mat3 rel = rotation(q_rel);
		const mat3 prev_inv = rotation(q_prev_inv);
		const double dp[3] = {
		        cur_pose.position[0] - prev_pose.position[0],
		        cur_pose.position[1] - prev_pose.position[1],
		        cur_pose.position[2] - prev_pose.position[2],
		};
		for (int i = 0; i < 3; ++i)
		{
			for (int j = 0; j < 3; ++j)
				r[i][j] = rel.m[i][j];
			t[i] = prev_inv.m[i][0] * dp[0] + prev_inv.m[i][1] * dp[1] + prev_inv.m[i][2] * dp[2];
		}

		const double l = std::tan(prev_fov.left), rr = std::tan(prev_fov.right);
		const double up = std::tan(prev_fov.up), dn = std::tan(prev_fov.down);
		ax = 2.0 / (rr - l);
		bx = (rr + l) / (rr - l);
		ay = 2.0 / (dn - up);
		by = (up + dn) / (dn - up);

		tan_l = std::tan(cur_fov.left);
		tan_r = std::tan(cur_fov.right);
		tan_u = std::tan(cur_fov.up);
		tan_d = std::tan(cur_fov.down);
	}

	bool motion(double u, double v, double d, double & mx, double & my) const
	{
		const double cx = (tan_l + (tan_r - tan_l) * u) * d;
		const double cy = (tan_u + (tan_d - tan_u) * v) * d;
		const double cz = -d;
		const double px = r[0][0] * cx + r[0][1] * cy + r[0][2] * cz + t[0];
		const double py = r[1][0] * cx + r[1][1] * cy + r[1][2] * cz + t[1];
		const double pz = r[2][0] * cx + r[2][1] * cy + r[2][2] * cz + t[2];
		const double w = -pz;
		if (w <= 1e-4)
			return false;
		const double prev_x = (ax * px + bx * pz) / w;
		const double prev_y = (ay * py + by * pz) / w;
		mx = (2 * u - 1) - prev_x;
		my = (2 * v - 1) - prev_y;
		return true;
	}
};

// Decoded meters for every code, with the headset's clamping (spacewarp_depth.frag.glsl)
std::vector<float> depth_lut(const flow_depth_frame & depth, int eye, float min_depth_m)
{
	const uint32_t count = 1u << depth.precision_bits;
	std::vector<float> lut(count);
	const double zn = depth.near_z[eye];
	const double zf = depth.far_z[eye];
	// stream_spacewarp.cpp: out_near = clamp(near, 0.05 (D16) / 0.02, 10), out_far = max(far, 2 out_near)
	const double out_near = std::clamp(zn, 0.05, 10.0);
	const double out_far = std::max(zf, out_near * 2);
	const double lo = std::max(out_near, double(min_depth_m));
	for (uint32_t c = 0; c < count; ++c)
	{
		const double raw = spacewarp_expand_to_unorm16(uint16_t(c), depth.precision_bits) / 65535.0;
		double d;
		if (depth.format == spacewarp_depth_format::d16_log_depth)
			d = zn * std::exp2(raw * std::log2(zf / zn));
		else
			d = (zn * zf) / std::max(zf - raw * (zf - zn), 1e-6);
		lut[c] = float(std::clamp(d, lo, std::max(out_far, lo)));
	}
	return lut;
}
} // namespace

namespace
{
struct vec3
{
	double x, y, z;
};
vec3 rotate_inv(const mat3 & m, vec3 v)
{
	return {m.m[0][0] * v.x + m.m[1][0] * v.y + m.m[2][0] * v.z,
	        m.m[0][1] * v.x + m.m[1][1] * v.y + m.m[2][1] * v.z,
	        m.m[0][2] * v.x + m.m[1][2] * v.y + m.m[2][2] * v.z};
}

vec3 rotate(const mat3 & m, vec3 v)
{
	return {m.m[0][0] * v.x + m.m[0][1] * v.y + m.m[0][2] * v.z,
	        m.m[1][0] * v.x + m.m[1][1] * v.y + m.m[1][2] * v.z,
	        m.m[2][0] * v.x + m.m[2][1] * v.y + m.m[2][2] * v.z};
}

// Overlay in its own space, as seen from the eye: the ray from the eye with view space
// direction d = (tx, ty, -1) is o + t * (a + tx * bx + ty * by) in layer space
struct local_overlay
{
	const flow_overlay * o;
	float ox, oy, oz;    // eye position in layer space
	float a[3], bx[3], by[3];
	float half_w, half_h; // quad
	float r2, min_z;      // cylinder: radius², -r cos(angle / 2) bound on z of the hit
	// Cells to test
	int x0, x1, y0, y1;
};

bool hits(const local_overlay & l, float tx, float ty)
{
	const float dx = l.a[0] + tx * l.bx[0] + ty * l.by[0];
	const float dy = l.a[1] + tx * l.bx[1] + ty * l.by[1];
	const float dz = l.a[2] + tx * l.bx[2] + ty * l.by[2];
	if (l.o->type == flow_overlay::kind::quad)
	{
		if (std::abs(dz) < 1e-9f)
			return false;
		const float t = -l.oz / dz;
		if (t <= 0)
			return false;
		return std::abs(l.ox + t * dx) <= l.half_w and std::abs(l.oy + t * dy) <= l.half_h;
	}
	// Cylinder around the layer y axis, arc centered on -z
	const float qa = dx * dx + dz * dz;
	if (qa < 1e-12f)
		return false;
	const float qb = 2 * (l.ox * dx + l.oz * dz);
	const float qc = l.ox * l.ox + l.oz * l.oz - l.r2;
	const float disc = qb * qb - 4 * qa * qc;
	if (disc < 0)
		return false;
	const float sq = std::sqrt(disc);
	for (const float t: {(-qb - sq) / (2 * qa), (-qb + sq) / (2 * qa)})
	{
		if (t <= 0)
			continue;
		// On the cylinder, |azimuth| <= angle / 2 <=> z <= -r cos(angle / 2)
		if (std::abs(l.oy + t * dy) <= l.half_h and l.oz + t * dz <= l.min_z)
			return true;
	}
	return false;
}
} // namespace

size_t flow_overlay_mask(std::span<const flow_overlay> overlays,
                         int eye,
                         const flow_pose & eye_pose,
                         const flow_fov & eye_fov,
                         uint32_t luma_width,
                         uint32_t luma_height,
                         uint32_t grid_width,
                         uint32_t grid_height,
                         std::vector<uint8_t> & mask)
{
	mask.assign(size_t(grid_width) * grid_height, 0);
	const double tl = std::tan(eye_fov.left), tr = std::tan(eye_fov.right);
	const double tu = std::tan(eye_fov.up), td = std::tan(eye_fov.down);
	// Cell centre -> tan: tx = tl + (tr - tl) * (8 x + 4) / luma_width
	const double sx = (tr - tl) * 8.0 / luma_width, cx = tl + (tr - tl) * 4.0 / luma_width;
	const double sy = (td - tu) * 8.0 / luma_height, cy = tu + (td - tu) * 4.0 / luma_height;

	const mat3 eye_r = rotation(normalized(eye_pose.orientation));
	std::vector<local_overlay> local;
	for (const auto & o: overlays)
	{
		if (not(o.eyes & (1u << eye)))
			continue;
		// layer -> view
		const mat3 layer_r = rotation(normalized(o.pose.orientation));
		mat3 r = layer_r;
		vec3 p{o.pose.position[0], o.pose.position[1], o.pose.position[2]};
		if (not o.view_space)
		{
			p = rotate_inv(eye_r, {p.x - eye_pose.position[0], p.y - eye_pose.position[1], p.z - eye_pose.position[2]});
			for (int i = 0; i < 3; ++i)
				for (int j = 0; j < 3; ++j)
					r.m[i][j] = eye_r.m[0][i] * layer_r.m[0][j] + eye_r.m[1][i] * layer_r.m[1][j] + eye_r.m[2][i] * layer_r.m[2][j];
		}
		local_overlay l{.o = &o};
		const vec3 eo = rotate_inv(r, {-p.x, -p.y, -p.z});
		l.ox = float(eo.x), l.oy = float(eo.y), l.oz = float(eo.z);
		const vec3 a = rotate_inv(r, {cx, cy, -1}), bx = rotate_inv(r, {sx, 0, 0}), by = rotate_inv(r, {0, sy, 0});
		l.a[0] = float(a.x), l.a[1] = float(a.y), l.a[2] = float(a.z);
		l.bx[0] = float(bx.x), l.bx[1] = float(bx.y), l.bx[2] = float(bx.z);
		l.by[0] = float(by.x), l.by[1] = float(by.y), l.by[2] = float(by.z);

		// Outline in layer space, for the cells to test
		std::vector<vec3> outline;
		if (o.type == flow_overlay::kind::quad)
		{
			l.half_w = 0.5f * o.width;
			l.half_h = 0.5f * o.height;
			for (int i = 0; i <= 4; ++i)
				for (const double sy_: {-1.0, 1.0})
				{
					outline.push_back({(i / 2.0 - 1) * l.half_w, sy_ * l.half_h, 0});
					outline.push_back({sy_ * l.half_w, (i / 2.0 - 1) * l.half_h, 0});
				}
		}
		else
		{
			if (o.radius <= 0 or o.aspect_ratio <= 0)
				continue;
			l.r2 = o.radius * o.radius;
			l.half_h = 0.5f * o.radius * o.central_angle / o.aspect_ratio;
			l.min_z = o.central_angle >= 2 * M_PI ? o.radius + 1 : -o.radius * std::cos(0.5 * o.central_angle);
			for (int i = 0; i <= 16; ++i)
			{
				const double th = (i / 16.0 - 0.5) * std::min<double>(o.central_angle, 2 * M_PI);
				for (const double sy_: {-1.0, 1.0})
					outline.push_back({o.radius * std::sin(th), sy_ * l.half_h, -o.radius * std::cos(th)});
			}
		}
		// Project the outline; if any point is near or behind the eye, test the whole grid.
		// A slightly concave cylinder between the samples can bulge past the box: pad it.
		bool full = false;
		double ux0 = 1e30, ux1 = -1e30, uy0 = 1e30, uy1 = -1e30;
		for (const auto & q: outline)
		{
			const vec3 v = rotate(r, q);
			const vec3 vp{v.x + p.x, v.y + p.y, v.z + p.z};
			if (vp.z > -0.02)
			{
				full = true;
				break;
			}
			const double qx = vp.x / -vp.z, qy = vp.y / -vp.z;
			ux0 = std::min(ux0, (qx - cx) / sx), ux1 = std::max(ux1, (qx - cx) / sx);
			uy0 = std::min(uy0, (qy - cy) / sy), uy1 = std::max(uy1, (qy - cy) / sy);
		}
		const int pad = 3;
		if (full)
			l.x0 = 0, l.x1 = int(grid_width) - 1, l.y0 = 0, l.y1 = int(grid_height) - 1;
		else
		{
			l.x0 = int(std::clamp(std::floor(ux0) - pad, 0.0, double(grid_width - 1)));
			l.x1 = int(std::clamp(std::ceil(ux1) + pad, -1.0, double(grid_width - 1)));
			l.y0 = int(std::clamp(std::floor(uy0) - pad, 0.0, double(grid_height - 1)));
			l.y1 = int(std::clamp(std::ceil(uy1) + pad, -1.0, double(grid_height - 1)));
			if (ux1 < -pad or uy1 < -pad or ux0 > grid_width + pad or uy0 > grid_height + pad)
				continue;
		}
		local.push_back(l);
	}

	size_t covered = 0;
	for (const auto & l: local)
		for (int y = l.y0; y <= l.y1; ++y)
		{
			uint8_t * row = mask.data() + size_t(y) * grid_width;
			for (int x = l.x0; x <= l.x1; ++x)
				if (not row[x] and hits(l, float(x), float(y)))
				{
					row[x] = 1;
					++covered;
				}
		}
	return covered;
}

bool flow_camera_motion(const flow_pose & cur_pose,
                        const flow_pose & prev_pose,
                        const flow_fov & cur_fov,
                        const flow_fov & prev_fov,
                        double u,
                        double v,
                        double d,
                        double & mx,
                        double & my)
{
	return camera_transform(cur_pose, prev_pose, cur_fov, prev_fov).motion(u, v, d, mx, my);
}

namespace
{
// SAD between the current image around a block and the previous image displaced by a motion,
// on a 3x3 window of the luma mip (12x12 luma pixels at mip 2: the 8x8 block and a margin).
// All samples share one sub pixel offset, so the bilinear weights are computed once.
class luma_verifier
{
	const uint8_t * cur = nullptr;
	const uint8_t * prev = nullptr;
	int w = 0, h = 0;
	float scale = 0.25f; // luma pixels -> mip pixels

public:
	static constexpr int samples = 9;

	luma_verifier(const flow_residual_input & in, int eye, bool enabled)
	{
		if (not enabled or not in.cur_luma[eye] or not in.prev_luma[eye] or in.luma_mip_width < 8 or in.luma_mip_height < 8)
			return;
		cur = in.cur_luma[eye];
		prev = in.prev_luma[eye];
		w = int(in.luma_mip_width);
		h = int(in.luma_mip_height);
		scale = 1.0f / float(1u << in.luma_shift);
	}

	explicit operator bool() const
	{
		return cur != nullptr;
	}

	// Block (bx, by) of 8x8 luma pixels; motion (mx, my) = cur - prev in luma pixels
	int sad(uint32_t bx, uint32_t by, float mx, float my) const
	{
		// Mip pixel j covers luma [j / scale, (j + 1) / scale): the block centre 8 b + 4 is at
		// mip coordinate (8 b + 4) * scale - 0.5 (pixel centres at integers)
		const int x0 = std::clamp(int(std::lround((8.0f * bx + 4.0f) * scale - 0.5f)) - 1, 0, w - 3);
		const int y0 = std::clamp(int(std::lround((8.0f * by + 4.0f) * scale - 0.5f)) - 1, 0, h - 3);
		const float fx = std::clamp(float(x0) - mx * scale, 0.0f, float(w - 4) + 0.999f);
		const float fy = std::clamp(float(y0) - my * scale, 0.0f, float(h - 4) + 0.999f);
		const int px = int(fx), py = int(fy);
		// 8 bit fixed point weights
		const int ax = int((fx - float(px)) * 256.0f), ay = int((fy - float(py)) * 256.0f);
		const int w00 = (256 - ax) * (256 - ay), w10 = ax * (256 - ay), w01 = (256 - ax) * ay, w11 = ax * ay;
		int sum = 0;
		for (int j = 0; j < 3; ++j)
		{
			const uint8_t * c = cur + size_t(y0 + j) * w + x0;
			const uint8_t * p0 = prev + size_t(py + j) * w + px;
			const uint8_t * p1 = p0 + w;
			for (int i = 0; i < 3; ++i)
			{
				const int v = (p0[i] * w00 + p0[i + 1] * w10 + p1[i] * w01 + p1[i + 1] * w11 + 32768) >> 16;
				sum += std::abs(int(c[i]) - v);
			}
		}
		return sum;
	}
};
} // namespace

bool compute_flow_residual(const flow_residual_input & in,
                           const flow_residual_params & params,
                           std::vector<int8_t> & out,
                           flow_residual_stats & stats)
{
	out.clear();
	stats = {};
	const auto * depth = in.depth;
	if (not depth or not depth->valid or depth->width == 0 or depth->height == 0 or
	    depth->precision_bits < spacewarp_min_precision_bits or depth->precision_bits > spacewarp_max_precision_bits or
	    depth->codes.size() != size_t(depth->width) * depth->height * 2 or
	    in.grid_width == 0 or in.grid_height == 0 or in.luma_width == 0 or in.luma_height == 0 or
	    not in.flow[0] or not in.flow[1])
		return false;

	const uint32_t gw = in.grid_width, gh = in.grid_height;
	const size_t cells = size_t(gw) * gh;
	out.assign(cells * 2 * 2, 0);
	stats.cells = cells * 2;

	const double half_w = in.luma_width * 0.5;
	const double half_h = in.luma_height * 0.5;
	const double dead_zone2 = double(params.dead_zone_px) * params.dead_zone_px;
	const double inv_step = 1.0 / params.step_px;
	const uint32_t dw = depth->width, dh = depth->height;

	for (int eye = 0; eye < 2; ++eye)
	{
		const camera_transform cam(in.cur_pose[eye], in.prev_pose[eye], in.cur_fov[eye], in.prev_fov[eye]);
		const auto lut = depth_lut(*depth, eye, params.min_depth_m);
		const uint16_t code_mask = uint16_t((1u << depth->precision_bits) - 1);
		const uint16_t * codes = depth->codes.data() + size_t(eye) * dw * dh;
		const int16_t * flow = in.flow[eye];
		const uint32_t * proj = in.projection[eye];
		int8_t * dst = out.data() + size_t(eye) * cells * 2;

		// Overlay cells, grown by overlay_margin
		std::vector<uint8_t> overlay_mask;
		if (not in.overlays.empty() and
		    flow_overlay_mask(in.overlays, eye, in.cur_pose[eye], in.cur_fov[eye], in.luma_width, in.luma_height, gw, gh, overlay_mask) and
		    params.overlay_margin > 0)
		{
			const int m = params.overlay_margin;
			std::vector<uint8_t> grown(overlay_mask.size(), 0);
			for (int y = 0; y < int(gh); ++y)
				for (int x = 0; x < int(gw); ++x)
				{
					if (not overlay_mask[size_t(y) * gw + x])
						continue;
					for (int yy = std::max(0, y - m); yy <= std::min(int(gh) - 1, y + m); ++yy)
						for (int xx = std::max(0, x - m); xx <= std::min(int(gw) - 1, x + m); ++xx)
							grown[size_t(yy) * gw + xx] = 1;
				}
			overlay_mask = std::move(grown);
		}

		// prev_view_pos = d * (tx * R0 + ty * R1 - R2) + t, split into per column and per row terms
		struct column
		{
			float bx, by, bz; // tx * R0
			float ndc;        // 2u - 1
			uint32_t depth_x;
		};
		std::vector<column> cols(gw);
		for (uint32_t x = 0; x < gw; ++x)
		{
			const double u = std::min((x * 8.0 + 4.0) / in.luma_width, 1.0);
			const double tx = cam.tan_l + (cam.tan_r - cam.tan_l) * u;
			cols[x] = {float(tx * cam.r[0][0]), float(tx * cam.r[1][0]), float(tx * cam.r[2][0]), float(2 * u - 1), std::min<uint32_t>(uint32_t(u * dw), dw - 1)};
		}
		const float tx0 = float(cam.t[0]), ty0 = float(cam.t[1]), tz0 = float(cam.t[2]);
		const float ax = float(cam.ax), bx = float(cam.bx), ay = float(cam.ay), by = float(cam.by);
		const float fhw = float(half_w), fhh = float(half_h);
		const float fdz2 = float(dead_zone2), finv_step = float(inv_step);
		const luma_verifier verifier(in, eye, params.verify);
		std::vector<std::array<float, 2>> cam_motion;
		if (verifier)
			cam_motion.resize(cells);

		for (uint32_t y = 0; y < gh; ++y)
		{
			const double v = std::min((y * 8.0 + 4.0) / in.luma_height, 1.0);
			const double ty = cam.tan_u + (cam.tan_d - cam.tan_u) * v;
			const float arx = float(ty * cam.r[0][1] - cam.r[0][2]);
			const float ary = float(ty * cam.r[1][1] - cam.r[1][2]);
			const float arz = float(ty * cam.r[2][1] - cam.r[2][2]);
			const float ndc_y = float(2 * v - 1);
			const uint16_t * depth_row = codes + size_t(std::min<uint32_t>(uint32_t(v * dh), dh - 1)) * dw;
			const size_t row = size_t(y) * gw;

			for (uint32_t x = 0; x < gw; ++x)
			{
				const column & c = cols[x];
				const size_t i = row + x;
				if (not overlay_mask.empty() and overlay_mask[i])
				{
					++stats.overlay;
					continue;
				}
				const float d = lut[depth_row[c.depth_x] & code_mask];
				const float px = d * (c.bx + arx) + tx0;
				const float py = d * (c.by + ary) + ty0;
				const float pz = d * (c.bz + arz) + tz0;
				if (pz >= -1e-4f)
				{
					++stats.rejected;
					continue;
				}
				const float inv_w = -1.0f / pz;
				// Camera motion cur_ndc - prev_ndc
				const float cmx = c.ndc - (ax * px + bx * pz) * inv_w;
				const float cmy = ndc_y - (ay * py + by * pz) * inv_w;

				// Residual in luma pixels: flow (-v in MV convention) minus camera motion
				float rx = -float(flow[2 * i]) - cmx * fhw;
				float ry = -float(flow[2 * i + 1]) - cmy * fhh;

				if (proj)
				{
					const uint32_t p = proj[i];
					const float pxx = float(int8_t(p & 0xff)) * (1.0f / 127);
					const float pxy = float(int8_t((p >> 8) & 0xff)) * (1.0f / 127);
					const float pyy = float(int8_t((p >> 16) & 0xff)) * (1.0f / 127);
					const float qx = pxx * rx + pxy * ry;
					const float qy = pxy * rx + pyy * ry;
					rx = qx;
					ry = qy;
				}

				if (rx * rx + ry * ry < fdz2)
					continue;

				const float sx = std::floor(rx * finv_step + 0.5f);
				const float sy = std::floor(ry * finv_step + 0.5f);
				if (sx < -127 or sx > 127 or sy < -127 or sy > 127)
				{
					++stats.rejected;
					continue;
				}
				if (verifier)
					cam_motion[i] = {cmx * fhw, cmy * fhh};
				dst[2 * i] = int8_t(sx);
				dst[2 * i + 1] = int8_t(sy);
			}
		}

		// Isolated cell removal
		if (params.min_neighbours > 0)
		{
			std::vector<uint8_t> nz(cells);
			for (size_t i = 0; i < cells; ++i)
				nz[i] = dst[2 * i] or dst[2 * i + 1];
			for (uint32_t y = 0; y < gh; ++y)
				for (uint32_t x = 0; x < gw; ++x)
				{
					const size_t i = size_t(y) * gw + x;
					if (not nz[i])
						continue;
					int n = 0;
					for (int oy = -1; oy <= 1; ++oy)
						for (int ox = -1; ox <= 1; ++ox)
						{
							const int xx = int(x) + ox, yy = int(y) + oy;
							if ((ox or oy) and xx >= 0 and yy >= 0 and xx < int(gw) and yy < int(gh))
								n += nz[size_t(yy) * gw + xx];
						}
					if (n < params.min_neighbours)
					{
						dst[2 * i] = 0;
						dst[2 * i + 1] = 0;
						++stats.isolated;
					}
				}
		}

		// Large residuals need neighbours moving the same way: objects move as a whole, block
		// matching failures (lost tracking, repeated patterns) are scattered
		if (params.large_px > 0)
		{
			const float large_steps = params.large_px / params.step_px;
			const float large2 = large_steps * large_steps;
			std::vector<int8_t> src(dst, dst + 2 * cells);
			for (uint32_t y = 0; y < gh; ++y)
				for (uint32_t x = 0; x < gw; ++x)
				{
					const size_t i = size_t(y) * gw + x;
					const float rx = src[2 * i], ry = src[2 * i + 1];
					const float r2 = rx * rx + ry * ry;
					if (r2 < large2)
						continue;
					int agree = 0;
					for (int oy = -1; oy <= 1; ++oy)
						for (int ox = -1; ox <= 1; ++ox)
						{
							const int xx = int(x) + ox, yy = int(y) + oy;
							if (not(ox or oy) or xx < 0 or yy < 0 or xx >= int(gw) or yy >= int(gh))
								continue;
							const size_t j = size_t(yy) * gw + xx;
							const float dx = src[2 * j] - rx, dy = src[2 * j + 1] - ry;
							// Within 30% of the residual length
							agree += dx * dx + dy * dy <= 0.09f * r2;
						}
					if (agree < params.large_neighbours)
					{
						dst[2 * i] = 0;
						dst[2 * i + 1] = 0;
						++stats.outliers;
					}
				}
		}

		// Verification against the images, largest residuals first, at most verify_max_cells
		// per eye; residuals left unverified are kept only from unverified_min_px
		if (verifier)
		{
			struct candidate
			{
				uint32_t i;
				int mag2;
			};
			std::vector<candidate> cand;
			for (size_t i = 0; i < cells; ++i)
				if (dst[2 * i] or dst[2 * i + 1])
					cand.push_back({uint32_t(i), dst[2 * i] * dst[2 * i] + dst[2 * i + 1] * dst[2 * i + 1]});
			const size_t n = std::min<size_t>(cand.size(), size_t(std::max(params.verify_max_cells, 0)));
			if (n < cand.size())
				std::nth_element(cand.begin(), cand.begin() + n, cand.end(), [](const candidate & a, const candidate & b) { return a.mag2 > b.mag2; });
			const float fstep = float(params.step_px);
			const int gain_sum = int(params.verify_gain * luma_verifier::samples);
			for (size_t k = 0; k < n; ++k)
			{
				const uint32_t i = cand[k].i;
				const uint32_t x = i % gw, y = i / gw;
				const auto [cx, cy] = cam_motion[i];
				const int sad_cam = verifier.sad(x, y, cx, cy);
				const int sad_res = verifier.sad(x, y, cx + dst[2 * i] * fstep, cy + dst[2 * i + 1] * fstep);
				if (float(sad_res) < params.verify_ratio * float(sad_cam) and sad_cam - sad_res >= gain_sum)
					++stats.verified;
				else
				{
					dst[2 * i] = 0;
					dst[2 * i + 1] = 0;
					++stats.unverified;
				}
			}
			const float min_steps = params.unverified_min_px / params.step_px;
			for (size_t k = n; k < cand.size(); ++k)
			{
				const uint32_t i = cand[k].i;
				if (float(cand[k].mag2) < min_steps * min_steps)
				{
					dst[2 * i] = 0;
					dst[2 * i + 1] = 0;
					++stats.unverified;
				}
				else
					++stats.over_cap;
			}
		}

		for (size_t i = 0; i < cells; ++i)
		{
			if (dst[2 * i] or dst[2 * i + 1])
			{
				++stats.nonzero;
				stats.sum_abs_px += std::sqrt(float(dst[2 * i] * dst[2 * i] + dst[2 * i + 1] * dst[2 * i + 1])) * params.step_px;
			}
		}
	}
	return true;
}

} // namespace wivrn
