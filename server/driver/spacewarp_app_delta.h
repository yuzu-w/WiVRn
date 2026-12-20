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

#pragma once

// Header-only 6DoF app_space_delta_pose tracker (zero Vulkan/Monado/GLM dependencies).
// Combines stereo World-to-View matrices from external depth IPC (WVD1 v2) with OpenXR
// eye poses to compute XrCompositionLayerSpaceWarpInfoFB::appSpaceDeltaPose:
//
//   delta = E_prev * (V_prev * inv(V_cur)) * inv(E_cur)
//
// so the client's inv(E_prev) * delta * E_cur cancels back to V_prev * inv(V_cur).
// Handles Unity LH-world -> RH-view matrices (det(R) == -1) and VRChat avatar scaling
// (scale = ipd_xr / ipd_world) cleanly.

#include "external_depth.h"
#include "wivrn_packets.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <optional>

namespace wivrn
{

class spacewarp_app_delta_tracker
{
public:
	struct input
	{
		uint64_t frame_id = 0;
		std::array<XrPosef, 2> eye_pose{};
		bool has_camera_pose = false;
		std::array<std::array<float, 12>, 2> view_matrix{};
		uint32_t pose_flags = 0;
		float ipd_world = 0.0f;
		std::array<float, 2> near_z{0.05f, 0.05f};
		std::array<float, 2> far_z{1000.0f, 1000.0f};
		bool discontinuity = false; // reset baseline (e.g. source switch or producer discontinuity)
	};

	enum class status : uint8_t
	{
		ok,
		first_frame,
		no_pose,
		oblique_proj,
		invalid_matrix,
		bad_ipd_or_scale,
		handedness_flip,
		scale_jump,
		dual_eye_mismatch,
		teleport,
	};

	struct output
	{
		status st = status::no_pose;
		std::optional<to_headset::spacewarp_data_shard::app_delta_t> app_delta;
		std::array<float, 2> scaled_near_z{};
		std::array<float, 2> scaled_far_z{};
		float scale = 1.0f;
		bool force_discontinuity = false;
	};

	void reset() noexcept
	{
		prev.valid = false;
	}

	output update(const input & in) noexcept
	{
		output out{};
		out.scaled_near_z = in.near_z;
		out.scaled_far_z = in.far_z;

		if (in.discontinuity)
			prev.valid = false;

		if (not in.has_camera_pose)
		{
			out.force_discontinuity = prev.valid;
			prev.valid = false;
			out.st = status::no_pose;
			return out;
		}

		if ((in.pose_flags & ext_depth_ipc::pose_flag_oblique_proj) != 0u)
		{
			out.force_discontinuity = prev.valid;
			prev.valid = false;
			out.st = status::oblique_proj;
			return out;
		}

		std::array<mat3, 2> cur_r{};
		std::array<vec3, 2> cur_t{};
		std::array<int, 2> det_signs{};
		for (size_t e = 0; e < 2; ++e)
		{
			if (not parse_and_validate_view(in.view_matrix[e], cur_r[e], cur_t[e], det_signs[e]) or
			    not is_valid_xr_pose(in.eye_pose[e]))
			{
				out.force_discontinuity = prev.valid;
				prev.valid = false;
				out.st = status::invalid_matrix;
				return out;
			}
		}

		if (det_signs[0] != det_signs[1])
		{
			out.force_discontinuity = prev.valid;
			prev.valid = false;
			out.st = status::invalid_matrix;
			return out;
		}
		const int det_sign = det_signs[0];

		// World-space eye positions: p_world = -R^T * t
		std::array<vec3, 2> p_world{};
		for (size_t e = 0; e < 2; ++e)
			p_world[e] = negate(mul_transpose(cur_r[e], cur_t[e]));

		const double ipd_v = length(sub(p_world[1], p_world[0]));
		if (not std::isfinite(ipd_v) or ipd_v < 0.003 or ipd_v > 2.5)
		{
			out.force_discontinuity = prev.valid;
			prev.valid = false;
			out.st = status::bad_ipd_or_scale;
			return out;
		}

		if (in.ipd_world > 0.0f)
		{
			if (not std::isfinite(in.ipd_world) or std::abs(ipd_v / double(in.ipd_world) - 1.0) > 0.05)
			{
				out.force_discontinuity = prev.valid;
				prev.valid = false;
				out.st = status::bad_ipd_or_scale;
				return out;
			}
		}

		std::array<mat3, 2> cur_er{};
		std::array<vec3, 2> cur_ep{};
		for (size_t e = 0; e < 2; ++e)
		{
			cur_er[e] = quat_to_mat3(normalized_quat(in.eye_pose[e].orientation));
			cur_ep[e] = to_vec3(in.eye_pose[e].position);
		}

		const double ipd_xr = length(sub(cur_ep[1], cur_ep[0]));
		if (not std::isfinite(ipd_xr) or ipd_xr < 0.025 or ipd_xr > 0.12)
		{
			out.force_discontinuity = prev.valid;
			prev.valid = false;
			out.st = status::bad_ipd_or_scale;
			return out;
		}

		const double scale = ipd_xr / ipd_v;
		if (not std::isfinite(scale) or scale < 0.02 or scale > 50.0)
		{
			out.force_discontinuity = prev.valid;
			prev.valid = false;
			out.st = status::bad_ipd_or_scale;
			return out;
		}

		out.scale = float(scale);
		for (size_t e = 0; e < 2; ++e)
		{
			out.scaled_near_z[e] = float(double(in.near_z[e]) * scale);
			out.scaled_far_z[e] = float(double(in.far_z[e]) * scale);
		}

		auto store_prev = [&] {
			prev.valid = true;
			prev.frame_id = in.frame_id;
			prev.r = cur_r;
			prev.t = cur_t;
			prev.er = cur_er;
			prev.ep = cur_ep;
			prev.det_sign = det_sign;
			prev.scale = scale;
		};

		if (not prev.valid or in.frame_id <= prev.frame_id)
		{
			store_prev();
			out.st = status::first_frame;
			return out;
		}

		if (det_sign != prev.det_sign)
		{
			store_prev();
			out.force_discontinuity = true;
			out.st = status::handedness_flip;
			return out;
		}

		if (std::abs(scale / prev.scale - 1.0) > 0.05)
		{
			store_prev();
			out.force_discontinuity = true;
			out.st = status::scale_jump;
			return out;
		}

		std::array<quat, 2> q_delta{};
		std::array<vec3, 2> p_delta{};
		for (size_t e = 0; e < 2; ++e)
		{
			// V_prev * inv(V_cur): R_rel = R_prev * R_cur^T (det == +1), t_rel = t_prev - R_rel * t_cur
			const mat3 r_rel = mul_ab_t(prev.r[e], cur_r[e]);
			const vec3 t_rel_xr = scale_vec(sub(prev.t[e], mul(r_rel, cur_t[e])), scale);

			// delta = E_prev * M_rel_xr * inv(E_cur)
			const mat3 r_delta = mul_ab_t(mul(prev.er[e], r_rel), cur_er[e]);
			const vec3 p_ec_local = mul_transpose(cur_er[e], cur_ep[e]);
			p_delta[e] = add(mul(prev.er[e], sub(t_rel_xr, mul(r_rel, p_ec_local))), prev.ep[e]);
			q_delta[e] = mat3_to_quat(r_delta);
		}

		// Dual-eye consistency check
		const double q_dot = std::clamp(std::abs(dot(q_delta[0], q_delta[1])), 0.0, 1.0);
		const double rot_diff = 2.0 * std::acos(q_dot);
		const vec3 p_avg = scale_vec(add(p_delta[0], p_delta[1]), 0.5);
		const double p_avg_len = length(p_avg);
		const double pos_diff = length(sub(p_delta[0], p_delta[1]));
		constexpr double max_rot_diff = 2.0 * std::numbers::pi / 180.0;
		const double max_pos_diff = std::max(0.05, 0.15 * p_avg_len + 0.02);

		if (not std::isfinite(rot_diff) or not std::isfinite(pos_diff) or
		    rot_diff > max_rot_diff or pos_diff > max_pos_diff)
		{
			store_prev();
			out.force_discontinuity = true;
			out.st = status::dual_eye_mismatch;
			return out;
		}

		// Combine eye quaternions on the same hemisphere
		const double raw_dot = dot(q_delta[0], q_delta[1]);
		const quat q1_aligned = raw_dot < 0.0 ? quat{-q_delta[1].x, -q_delta[1].y, -q_delta[1].z, -q_delta[1].w} : q_delta[1];
		quat q_avg = normalize(quat{
		        q_delta[0].x + q1_aligned.x,
		        q_delta[0].y + q1_aligned.y,
		        q_delta[0].z + q1_aligned.z,
		        q_delta[0].w + q1_aligned.w,
		});
		if (q_avg.w < 0.0)
			q_avg = {-q_avg.x, -q_avg.y, -q_avg.z, -q_avg.w};

		const double angle = 2.0 * std::acos(std::clamp(std::abs(q_avg.w), 0.0, 1.0));
		constexpr double max_angle = 45.0 * std::numbers::pi / 180.0;
		if (not std::isfinite(p_avg_len) or not std::isfinite(angle) or
		    p_avg_len > 2.0 or angle > max_angle)
		{
			store_prev();
			out.force_discontinuity = true;
			out.st = status::teleport;
			return out;
		}

		XrPosef avg_pose{
		        .orientation = {0.0f, 0.0f, 0.0f, 1.0f},
		        .position = {0.0f, 0.0f, 0.0f},
		};
		if (p_avg_len >= 1e-5 or angle >= 1e-5)
		{
			avg_pose.orientation = {
			        float(q_avg.x),
			        float(q_avg.y),
			        float(q_avg.z),
			        float(q_avg.w),
			};
			avg_pose.position = {
			        float(p_avg.x),
			        float(p_avg.y),
			        float(p_avg.z),
			};
		}

		out.app_delta = to_headset::spacewarp_data_shard::app_delta_t{
		        .prev_frame_idx = prev.frame_id,
		        .pose = avg_pose,
		};
		out.st = status::ok;
		store_prev();
		return out;
	}

private:
	struct vec3
	{
		double x = 0.0;
		double y = 0.0;
		double z = 0.0;
	};

	struct quat
	{
		double x = 0.0;
		double y = 0.0;
		double z = 0.0;
		double w = 1.0;
	};

	struct mat3
	{
		double m[3][3]{};
	};

	struct prev_state
	{
		bool valid = false;
		uint64_t frame_id = 0;
		std::array<mat3, 2> r{};
		std::array<vec3, 2> t{};
		std::array<mat3, 2> er{};
		std::array<vec3, 2> ep{};
		int det_sign = 1;
		double scale = 1.0;
	};

	prev_state prev{};

	static vec3 to_vec3(const XrVector3f & v) noexcept
	{
		return {double(v.x), double(v.y), double(v.z)};
	}

	static vec3 add(vec3 a, vec3 b) noexcept
	{
		return {a.x + b.x, a.y + b.y, a.z + b.z};
	}

	static vec3 sub(vec3 a, vec3 b) noexcept
	{
		return {a.x - b.x, a.y - b.y, a.z - b.z};
	}

	static vec3 negate(vec3 a) noexcept
	{
		return {-a.x, -a.y, -a.z};
	}

	static vec3 scale_vec(vec3 a, double s) noexcept
	{
		return {a.x * s, a.y * s, a.z * s};
	}

	static double length(vec3 a) noexcept
	{
		return std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z);
	}

	static double dot(quat a, quat b) noexcept
	{
		return a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
	}

	static quat normalize(quat q) noexcept
	{
		const double n = std::sqrt(dot(q, q));
		if (n > 0.0)
			return {q.x / n, q.y / n, q.z / n, q.w / n};
		return {0.0, 0.0, 0.0, 1.0};
	}

	static quat normalized_quat(const XrQuaternionf & q) noexcept
	{
		return normalize({double(q.x), double(q.y), double(q.z), double(q.w)});
	}

	static vec3 mul(const mat3 & m, vec3 v) noexcept
	{
		return {
		        m.m[0][0] * v.x + m.m[0][1] * v.y + m.m[0][2] * v.z,
		        m.m[1][0] * v.x + m.m[1][1] * v.y + m.m[1][2] * v.z,
		        m.m[2][0] * v.x + m.m[2][1] * v.y + m.m[2][2] * v.z,
		};
	}

	static vec3 mul_transpose(const mat3 & m, vec3 v) noexcept
	{
		return {
		        m.m[0][0] * v.x + m.m[1][0] * v.y + m.m[2][0] * v.z,
		        m.m[0][1] * v.x + m.m[1][1] * v.y + m.m[2][1] * v.z,
		        m.m[0][2] * v.x + m.m[1][2] * v.y + m.m[2][2] * v.z,
		};
	}

	static mat3 mul(const mat3 & a, const mat3 & b) noexcept
	{
		mat3 out{};
		for (int i = 0; i < 3; ++i)
			for (int j = 0; j < 3; ++j)
				out.m[i][j] = a.m[i][0] * b.m[0][j] + a.m[i][1] * b.m[1][j] + a.m[i][2] * b.m[2][j];
		return out;
	}

	static mat3 mul_ab_t(const mat3 & a, const mat3 & b) noexcept
	{
		mat3 out{};
		for (int i = 0; i < 3; ++i)
			for (int j = 0; j < 3; ++j)
				out.m[i][j] = a.m[i][0] * b.m[j][0] + a.m[i][1] * b.m[j][1] + a.m[i][2] * b.m[j][2];
		return out;
	}

	static double det3(const mat3 & m) noexcept
	{
		return m.m[0][0] * (m.m[1][1] * m.m[2][2] - m.m[1][2] * m.m[2][1]) -
		       m.m[0][1] * (m.m[1][0] * m.m[2][2] - m.m[1][2] * m.m[2][0]) +
		       m.m[0][2] * (m.m[1][0] * m.m[2][1] - m.m[1][1] * m.m[2][0]);
	}

	static mat3 quat_to_mat3(quat q) noexcept
	{
		const double x = q.x, y = q.y, z = q.z, w = q.w;
		return {{
		        {1.0 - 2.0 * (y * y + z * z), 2.0 * (x * y - z * w), 2.0 * (x * z + y * w)},
		        {2.0 * (x * y + z * w), 1.0 - 2.0 * (x * x + z * z), 2.0 * (y * z - x * w)},
		        {2.0 * (x * z - y * w), 2.0 * (y * z + x * w), 1.0 - 2.0 * (x * x + y * y)},
		}};
	}

	static quat mat3_to_quat(const mat3 & r) noexcept
	{
		// Shepperd's method for proper SO(3) rotation matrices
		const double tr = r.m[0][0] + r.m[1][1] + r.m[2][2];
		quat q{};
		if (tr > 0.0)
		{
			const double s = std::sqrt(tr + 1.0) * 2.0;
			q.w = 0.25 * s;
			q.x = (r.m[2][1] - r.m[1][2]) / s;
			q.y = (r.m[0][2] - r.m[2][0]) / s;
			q.z = (r.m[1][0] - r.m[0][1]) / s;
		}
		else if (r.m[0][0] > r.m[1][1] and r.m[0][0] > r.m[2][2])
		{
			const double s = std::sqrt(1.0 + r.m[0][0] - r.m[1][1] - r.m[2][2]) * 2.0;
			q.w = (r.m[2][1] - r.m[1][2]) / s;
			q.x = 0.25 * s;
			q.y = (r.m[0][1] + r.m[1][0]) / s;
			q.z = (r.m[0][2] + r.m[2][0]) / s;
		}
		else if (r.m[1][1] > r.m[2][2])
		{
			const double s = std::sqrt(1.0 + r.m[1][1] - r.m[0][0] - r.m[2][2]) * 2.0;
			q.w = (r.m[0][2] - r.m[2][0]) / s;
			q.x = (r.m[0][1] + r.m[1][0]) / s;
			q.y = 0.25 * s;
			q.z = (r.m[1][2] + r.m[2][1]) / s;
		}
		else
		{
			const double s = std::sqrt(1.0 + r.m[2][2] - r.m[0][0] - r.m[1][1]) * 2.0;
			q.w = (r.m[1][0] - r.m[0][1]) / s;
			q.x = (r.m[0][2] + r.m[2][0]) / s;
			q.y = (r.m[1][2] + r.m[2][1]) / s;
			q.z = 0.25 * s;
		}
		q = normalize(q);
		if (q.w < 0.0)
			q = {-q.x, -q.y, -q.z, -q.w};
		return q;
	}

	static bool is_valid_xr_pose(const XrPosef & p) noexcept
	{
		if (not std::isfinite(p.orientation.x) or
		    not std::isfinite(p.orientation.y) or
		    not std::isfinite(p.orientation.z) or
		    not std::isfinite(p.orientation.w) or
		    not std::isfinite(p.position.x) or
		    not std::isfinite(p.position.y) or
		    not std::isfinite(p.position.z))
			return false;
		const double q_len2 =
		        double(p.orientation.x) * p.orientation.x +
		        double(p.orientation.y) * p.orientation.y +
		        double(p.orientation.z) * p.orientation.z +
		        double(p.orientation.w) * p.orientation.w;
		return q_len2 >= 0.25 and q_len2 <= 4.0;
	}

	static bool parse_and_validate_view(const std::array<float, 12> & raw, mat3 & out_r, vec3 & out_t, int & out_det_sign) noexcept
	{
		for (float v: raw)
			if (not std::isfinite(v))
				return false;

		for (int r = 0; r < 3; ++r)
		{
			for (int c = 0; c < 3; ++c)
				out_r.m[r][c] = double(raw[4 * r + c]);
		}
		out_t = {double(raw[3]), double(raw[7]), double(raw[11])};

		// Check R^T R == I
		for (int i = 0; i < 3; ++i)
		{
			for (int j = 0; j < 3; ++j)
			{
				const double val = out_r.m[0][i] * out_r.m[0][j] +
				                   out_r.m[1][i] * out_r.m[1][j] +
				                   out_r.m[2][i] * out_r.m[2][j];
				const double expected = (i == j) ? 1.0 : 0.0;
				if (std::abs(val - expected) > 1e-2)
					return false;
			}
		}

		const double det = det3(out_r);
		if (std::abs(std::abs(det) - 1.0) > 1e-2)
			return false;
		out_det_sign = det >= 0.0 ? 1 : -1;
		return true;
	}
};

} // namespace wivrn
