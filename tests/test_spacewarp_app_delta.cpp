/*
 * WiVRn VR streaming - SpaceWarp 6DoF app_space_delta_pose tracker unit tests
 *
 * Build & run:
 *   g++ -std=c++23 -O2 -Wall -Wextra -Werror -Wno-missing-field-initializers -Wno-unused-parameter -Wno-sign-compare \
 *     -Icommon -Iserver/driver -isystem external \
 *     tests/test_spacewarp_app_delta.cpp common/smp.cpp common/crypto.cpp -lcrypto -o /tmp/test_spacewarp_app_delta
 *   /tmp/test_spacewarp_app_delta
 */

#include "spacewarp_app_delta.h"

#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <numbers>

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

struct dvec3
{
	double x = 0.0, y = 0.0, z = 0.0;
};

struct dquat
{
	double x = 0.0, y = 0.0, z = 0.0, w = 1.0;
};

struct dmat3
{
	double m[3][3]{};
};

dvec3 add(dvec3 a, dvec3 b)
{
	return {a.x + b.x, a.y + b.y, a.z + b.z};
}

dvec3 sub(dvec3 a, dvec3 b)
{
	return {a.x - b.x, a.y - b.y, a.z - b.z};
}

dvec3 scale(dvec3 a, double s)
{
	return {a.x * s, a.y * s, a.z * s};
}

double len(dvec3 a)
{
	return std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z);
}

dquat norm(dquat q)
{
	const double n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
	return {q.x / n, q.y / n, q.z / n, q.w / n};
}

dquat mul(dquat a, dquat b)
{
	return {
	        a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
	        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
	        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
	        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z,
	};
}

dquat from_euler_yxz(double yaw_deg, double pitch_deg, double roll_deg)
{
	const double r = std::numbers::pi / 180.0;
	const double hy = 0.5 * yaw_deg * r;
	const double hp = 0.5 * pitch_deg * r;
	const double hr = 0.5 * roll_deg * r;
	const dquat qy{0.0, std::sin(hy), 0.0, std::cos(hy)};
	const dquat qx{std::sin(hp), 0.0, 0.0, std::cos(hp)};
	const dquat qz{0.0, 0.0, std::sin(hr), std::cos(hr)};
	return norm(mul(mul(qy, qx), qz));
}

dmat3 qmat(dquat q)
{
	q = norm(q);
	const double x = q.x, y = q.y, z = q.z, w = q.w;
	return {{
	        {1.0 - 2.0 * (y * y + z * z), 2.0 * (x * y - z * w), 2.0 * (x * z + y * w)},
	        {2.0 * (x * y + z * w), 1.0 - 2.0 * (x * x + z * z), 2.0 * (y * z - x * w)},
	        {2.0 * (x * z - y * w), 2.0 * (y * z + x * w), 1.0 - 2.0 * (x * x + y * y)},
	}};
}

dvec3 mul(const dmat3 & m, dvec3 v)
{
	return {
	        m.m[0][0] * v.x + m.m[0][1] * v.y + m.m[0][2] * v.z,
	        m.m[1][0] * v.x + m.m[1][1] * v.y + m.m[1][2] * v.z,
	        m.m[2][0] * v.x + m.m[2][1] * v.y + m.m[2][2] * v.z,
	};
}

dvec3 mul_t(const dmat3 & m, dvec3 v)
{
	return {
	        m.m[0][0] * v.x + m.m[1][0] * v.y + m.m[2][0] * v.z,
	        m.m[0][1] * v.x + m.m[1][1] * v.y + m.m[2][1] * v.z,
	        m.m[0][2] * v.x + m.m[1][2] * v.y + m.m[2][2] * v.z,
	};
}

dmat3 mul(const dmat3 & a, const dmat3 & b)
{
	dmat3 out{};
	for (int i = 0; i < 3; ++i)
		for (int j = 0; j < 3; ++j)
			out.m[i][j] = a.m[i][0] * b.m[0][j] + a.m[i][1] * b.m[1][j] + a.m[i][2] * b.m[2][j];
	return out;
}

XrPosef make_xr_pose(dvec3 p, dquat q)
{
	q = norm(q);
	return {
	        .orientation = {float(q.x), float(q.y), float(q.z), float(q.w)},
	        .position = {float(p.x), float(p.y), float(p.z)},
	};
}

struct rig_state
{
	double ipd_xr = 0.064;
	double avatar_scale = 1.0; // world_units / xr_meters (e.g. 5.0 for giant? Wait: world IPD = ipd_xr * world_per_meter)
	dvec3 hmd_pos{};
	dquat hmd_rot{};
	dvec3 app_pos{};
	dquat app_rot{};
	bool unity_lh_world = true;
};

// Mirror of Unity LH-world (+Z forward) -> RH-view (-Z forward) mapping via Z-flip S_z = diag(1, 1, -1).
// For an OpenXR eye pose E = (p_e, q_e) in tracking space, avatar world units = world_per_meter * xr_meters.
std::array<XrPosef, 2> make_eyes(const rig_state & s)
{
	const dmat3 r_hmd = qmat(s.hmd_rot);
	const dvec3 half_ipd = mul(r_hmd, dvec3{0.5 * s.ipd_xr, 0.0, 0.0});
	return {
	        make_xr_pose(sub(s.hmd_pos, half_ipd), s.hmd_rot),
	        make_xr_pose(add(s.hmd_pos, half_ipd), s.hmd_rot),
	};
}

std::array<std::array<float, 12>, 2> make_views(const rig_state & s, const std::array<XrPosef, 2> & eyes)
{
	// world_per_meter = 1 / s.avatar_scale (so scale = ipd_xr / ipd_v = s.avatar_scale)
	const double world_per_meter = 1.0 / s.avatar_scale;
	const dmat3 r_app = qmat(s.app_rot);
	// S_z flips Z between RH OpenXR tracking/world and LH Unity world
	const dmat3 sz{{{1, 0, 0}, {0, 1, 0}, {0, 0, s.unity_lh_world ? -1.0 : 1.0}}};

	std::array<std::array<float, 12>, 2> out{};
	for (size_t e = 0; e < 2; ++e)
	{
		const dquat q_eye{eyes[e].orientation.x, eyes[e].orientation.y, eyes[e].orientation.z, eyes[e].orientation.w};
		const dvec3 p_eye{eyes[e].position.x, eyes[e].position.y, eyes[e].position.z};
		const dmat3 r_cam_rh = mul(r_app, qmat(q_eye));
		const dvec3 p_cam_rh = add(s.app_pos, mul(r_app, scale(p_eye, world_per_meter)));

		// x_view = R_cam_rh^T * (x_world_rh - p_cam_rh) = (R_cam_rh^T * S_z) * (S_z * x_world_rh - S_z * p_cam_rh)
		const dmat3 r_view = mul(dmat3{{{r_cam_rh.m[0][0], r_cam_rh.m[1][0], r_cam_rh.m[2][0]},
		                                {r_cam_rh.m[0][1], r_cam_rh.m[1][1], r_cam_rh.m[2][1]},
		                                {r_cam_rh.m[0][2], r_cam_rh.m[1][2], r_cam_rh.m[2][2]}}},
		                         sz);
		const dvec3 p_world = mul(sz, p_cam_rh);
		const dvec3 t_view = scale(mul(r_view, p_world), -1.0);
		for (int r = 0; r < 3; ++r)
		{
			out[e][4 * r + 0] = float(r_view.m[r][0]);
			out[e][4 * r + 1] = float(r_view.m[r][1]);
			out[e][4 * r + 2] = float(r_view.m[r][2]);
			out[e][4 * r + 3] = float((r == 0 ? t_view.x : r == 1 ? t_view.y : t_view.z));
		}
	}
	return out;
}

dvec3 apply_pose(const XrPosef & p, dvec3 v)
{
	const dmat3 r = qmat({p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w});
	return add(mul(r, v), {p.position.x, p.position.y, p.position.z});
}

dvec3 apply_inv_pose(const XrPosef & p, dvec3 v)
{
	const dmat3 r = qmat({p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w});
	return mul_t(r, sub(v, {p.position.x, p.position.y, p.position.z}));
}

double quat_angle_rad(const XrQuaternionf & q)
{
	const dquat n = norm({q.x, q.y, q.z, q.w});
	return 2.0 * std::acos(std::clamp(std::abs(n.w), 0.0, 1.0));
}

// Reproduces client/scenes/stream_spacewarp.cpp: inv(E_prev) * delta * E_cur * p_cur_view == p_prev_view
void verify_reprojection(
        const std::array<XrPosef, 2> & prev_eyes,
        const std::array<XrPosef, 2> & cur_eyes,
        const std::array<std::array<float, 12>, 2> & prev_views,
        const std::array<std::array<float, 12>, 2> & cur_views,
        double scale_xr_per_world,
        const XrPosef & delta,
        double tol = 1e-4)
{
	const dvec3 world_pts[] = {{0.0, 1.5, 3.0}, {-1.2, 0.8, 5.5}, {2.0, 2.2, 1.8}, {0.3, -0.5, 10.0}};
	for (size_t e = 0; e < 2; ++e)
	{
		for (const auto & pw: world_pts)
		{
			auto view_pt = [&](const std::array<float, 12> & m) -> dvec3 {
				return {
				        (m[0] * pw.x + m[1] * pw.y + m[2] * pw.z + m[3]) * scale_xr_per_world,
				        (m[4] * pw.x + m[5] * pw.y + m[6] * pw.z + m[7]) * scale_xr_per_world,
				        (m[8] * pw.x + m[9] * pw.y + m[10] * pw.z + m[11]) * scale_xr_per_world,
				};
			};
			const dvec3 p_cur = view_pt(cur_views[e]);
			const dvec3 p_prev = view_pt(prev_views[e]);
			const dvec3 p_reproj = apply_inv_pose(prev_eyes[e], apply_pose(delta, apply_pose(cur_eyes[e], p_cur)));
			const double err = len(sub(p_reproj, p_prev));
			CHECK(err < tol);
		}
	}
}

void test_pure_hmd_unity_lh()
{
	spacewarp_app_delta_tracker tracker;
	rig_state s{.hmd_pos = {0.0, 1.6, 0.0}, .hmd_rot = from_euler_yxz(10, -5, 2), .app_pos = {3.0, 0.5, -2.0}, .app_rot = from_euler_yxz(35, 0, 0)};
	auto e0 = make_eyes(s);
	auto v0 = make_views(s, e0);
	auto r0 = tracker.update({.frame_id = 1, .eye_pose = e0, .has_camera_pose = true, .view_matrix = v0, .pose_flags = ext_depth_ipc::pose_flag_left_handed_world, .ipd_world = float(s.ipd_xr)});
	CHECK(r0.st == spacewarp_app_delta_tracker::status::first_frame);
	CHECK(not r0.app_delta.has_value());
	CHECK(not r0.force_discontinuity);

	s.hmd_pos = {0.15, 1.65, -0.08};
	s.hmd_rot = from_euler_yxz(-18, 12, -4);
	auto e1 = make_eyes(s);
	auto v1 = make_views(s, e1);
	auto r1 = tracker.update({.frame_id = 2, .eye_pose = e1, .has_camera_pose = true, .view_matrix = v1, .pose_flags = ext_depth_ipc::pose_flag_left_handed_world, .ipd_world = float(s.ipd_xr)});
	CHECK(r1.st == spacewarp_app_delta_tracker::status::ok);
	CHECK(r1.app_delta.has_value());
	CHECK(r1.app_delta->prev_frame_idx == 1);
	CHECK(len({r1.app_delta->pose.position.x, r1.app_delta->pose.position.y, r1.app_delta->pose.position.z}) < 1e-4);
	CHECK(quat_angle_rad(r1.app_delta->pose.orientation) < 1e-4);
	verify_reprojection(e0, e1, v0, v1, 1.0, r1.app_delta->pose);
	std::printf("[PASS] pure HMD movement with Unity LH world (det=-1) yields identity app_delta\n");
}

void test_avatar_scaling()
{
	for (double s_factor: {0.2, 5.0})
	{
		spacewarp_app_delta_tracker tracker;
		rig_state s{.avatar_scale = s_factor, .hmd_pos = {0.0, 1.6, 0.0}, .hmd_rot = from_euler_yxz(0, 0, 0)};
		auto e0 = make_eyes(s);
		auto v0 = make_views(s, e0);
		const float ipd_w = float(s.ipd_xr / s_factor);
		auto r0 = tracker.update({
		        .frame_id = 10,
		        .eye_pose = e0,
		        .has_camera_pose = true,
		        .view_matrix = v0,
		        .ipd_world = ipd_w,
		        .near_z = {0.01f, 0.01f},
		        .far_z = {1000.0f, 1000.0f},
		});
		CHECK(r0.st == spacewarp_app_delta_tracker::status::first_frame);
		CHECK(std::abs(r0.scale - float(s_factor)) < 1e-3f);
		CHECK(std::abs(r0.scaled_near_z[0] - float(0.01 * s_factor)) < 1e-4f);
		CHECK(std::abs(r0.scaled_far_z[0] - float(1000.0 * s_factor)) < 1e-1f);

		s.hmd_pos = {0.1, 1.55, -0.12};
		s.hmd_rot = from_euler_yxz(15, -8, 3);
		auto e1 = make_eyes(s);
		auto v1 = make_views(s, e1);
		auto r1 = tracker.update({
		        .frame_id = 11,
		        .eye_pose = e1,
		        .has_camera_pose = true,
		        .view_matrix = v1,
		        .ipd_world = ipd_w,
		        .near_z = {0.01f, 0.01f},
		        .far_z = {1000.0f, 1000.0f},
		});
		CHECK(r1.st == spacewarp_app_delta_tracker::status::ok);
		CHECK(r1.app_delta.has_value());
		CHECK(len({r1.app_delta->pose.position.x, r1.app_delta->pose.position.y, r1.app_delta->pose.position.z}) < 1e-4);
		CHECK(quat_angle_rad(r1.app_delta->pose.orientation) < 1e-4);
		verify_reprojection(e0, e1, v0, v1, s_factor, r1.app_delta->pose);
	}
	std::printf("[PASS] avatar scaling (0.2x tiny, 5.0x giant) clip scaling and identity app_delta\n");
}

void test_locomotion_turn_and_combined()
{
	// Pure forward/strafe translation
	{
		spacewarp_app_delta_tracker tracker;
		rig_state s{.hmd_pos = {0.0, 1.6, 0.0}, .hmd_rot = from_euler_yxz(20, 5, 0), .app_pos = {1.0, 0.0, 2.0}};
		auto e0 = make_eyes(s);
		auto v0 = make_views(s, e0);
		tracker.update({.frame_id = 1, .eye_pose = e0, .has_camera_pose = true, .view_matrix = v0, .ipd_world = float(s.ipd_xr)});

		s.app_pos = {1.25, 0.05, 1.6}; // strafe +0.25, up +0.05, forward -0.40
		auto e1 = make_eyes(s);
		auto v1 = make_views(s, e1);
		auto r1 = tracker.update({.frame_id = 2, .eye_pose = e1, .has_camera_pose = true, .view_matrix = v1, .ipd_world = float(s.ipd_xr)});
		CHECK(r1.st == spacewarp_app_delta_tracker::status::ok);
		CHECK(r1.app_delta.has_value());
		verify_reprojection(e0, e1, v0, v1, 1.0, r1.app_delta->pose);
		// appSpaceDeltaPose maps current rig/app space into previous rig/app space: camera moved +dp => delta = +dp
		CHECK(std::abs(r1.app_delta->pose.position.x - (+0.25f)) < 1e-3f);
		CHECK(std::abs(r1.app_delta->pose.position.y - (+0.05f)) < 1e-3f);
		CHECK(std::abs(r1.app_delta->pose.position.z - (-0.40f)) < 1e-3f);
	}

	// Pure yaw / pitch / roll smooth turn
	{
		spacewarp_app_delta_tracker tracker;
		rig_state s{.hmd_pos = {0.0, 1.6, 0.0}, .hmd_rot = from_euler_yxz(0, 0, 0), .app_pos = {0.0, 0.0, 0.0}, .app_rot = from_euler_yxz(0, 0, 0)};
		auto e0 = make_eyes(s);
		auto v0 = make_views(s, e0);
		tracker.update({.frame_id = 1, .eye_pose = e0, .has_camera_pose = true, .view_matrix = v0, .ipd_world = float(s.ipd_xr)});

		s.app_rot = from_euler_yxz(12.0, -6.0, 4.0);
		auto e1 = make_eyes(s);
		auto v1 = make_views(s, e1);
		auto r1 = tracker.update({.frame_id = 2, .eye_pose = e1, .has_camera_pose = true, .view_matrix = v1, .ipd_world = float(s.ipd_xr)});
		CHECK(r1.st == spacewarp_app_delta_tracker::status::ok);
		CHECK(r1.app_delta.has_value());
		verify_reprojection(e0, e1, v0, v1, 1.0, r1.app_delta->pose);
	}

	// Combined HMD + locomotion + smooth turn + avatar scaling
	{
		spacewarp_app_delta_tracker tracker;
		rig_state s{
		        .avatar_scale = 2.5,
		        .hmd_pos = {0.2, 1.5, -0.3},
		        .hmd_rot = from_euler_yxz(-25, 10, -5),
		        .app_pos = {10.0, 2.0, -7.0},
		        .app_rot = from_euler_yxz(40, -3, 2),
		};
		auto e0 = make_eyes(s);
		auto v0 = make_views(s, e0);
		const float ipd_w = float(s.ipd_xr / s.avatar_scale);
		tracker.update({.frame_id = 100, .eye_pose = e0, .has_camera_pose = true, .view_matrix = v0, .ipd_world = ipd_w});

		s.hmd_pos = {0.28, 1.54, -0.22};
		s.hmd_rot = from_euler_yxz(-15, 4, 2);
		s.app_pos = {10.15, 2.03, -6.82};
		s.app_rot = from_euler_yxz(52, -1, 0);
		auto e1 = make_eyes(s);
		auto v1 = make_views(s, e1);
		auto r1 = tracker.update({.frame_id = 101, .eye_pose = e1, .has_camera_pose = true, .view_matrix = v1, .ipd_world = ipd_w});
		CHECK(r1.st == spacewarp_app_delta_tracker::status::ok);
		CHECK(r1.app_delta.has_value());
		verify_reprojection(e0, e1, v0, v1, s.avatar_scale, r1.app_delta->pose, 5e-4);
	}
	std::printf("[PASS] locomotion, smooth turn, and combined HMD+app+scaling exact reprojection (< 5e-4 m)\n");
}

void test_safety_gates()
{
	rig_state s{.hmd_pos = {0.0, 1.6, 0.0}, .hmd_rot = from_euler_yxz(0, 0, 0)};
	auto e0 = make_eyes(s);
	auto v0 = make_views(s, e0);

	// Oblique projection
	{
		spacewarp_app_delta_tracker tracker;
		tracker.update({.frame_id = 1, .eye_pose = e0, .has_camera_pose = true, .view_matrix = v0, .ipd_world = float(s.ipd_xr)});
		auto r = tracker.update({.frame_id = 2, .eye_pose = e0, .has_camera_pose = true, .view_matrix = v0, .pose_flags = ext_depth_ipc::pose_flag_oblique_proj, .ipd_world = float(s.ipd_xr)});
		CHECK(r.st == spacewarp_app_delta_tracker::status::oblique_proj);
		CHECK(r.force_discontinuity);
		CHECK(not r.app_delta.has_value());
	}

	// Handedness flip (-1 -> +1)
	{
		spacewarp_app_delta_tracker tracker;
		tracker.update({.frame_id = 1, .eye_pose = e0, .has_camera_pose = true, .view_matrix = v0, .ipd_world = float(s.ipd_xr)});
		rig_state s_rh = s;
		s_rh.unity_lh_world = false;
		auto v_rh = make_views(s_rh, e0);
		auto r = tracker.update({.frame_id = 2, .eye_pose = e0, .has_camera_pose = true, .view_matrix = v_rh, .ipd_world = float(s.ipd_xr)});
		CHECK(r.st == spacewarp_app_delta_tracker::status::handedness_flip);
		CHECK(r.force_discontinuity);
		CHECK(not r.app_delta.has_value());
	}

	// Scale jump > 5%
	{
		spacewarp_app_delta_tracker tracker;
		tracker.update({.frame_id = 1, .eye_pose = e0, .has_camera_pose = true, .view_matrix = v0, .ipd_world = float(s.ipd_xr)});
		rig_state s_big = s;
		s_big.avatar_scale = 1.2;
		auto v_big = make_views(s_big, e0);
		auto r = tracker.update({.frame_id = 2, .eye_pose = e0, .has_camera_pose = true, .view_matrix = v_big, .ipd_world = float(s.ipd_xr / 1.2)});
		CHECK(r.st == spacewarp_app_delta_tracker::status::scale_jump);
		CHECK(r.force_discontinuity);
		CHECK(not r.app_delta.has_value());
	}

	// Dual-eye mismatch
	{
		spacewarp_app_delta_tracker tracker;
		tracker.update({.frame_id = 1, .eye_pose = e0, .has_camera_pose = true, .view_matrix = v0, .ipd_world = float(s.ipd_xr)});
		auto v_bad = v0;
		// Shift right eye translation by 0.2m while keeping left eye fixed
		v_bad[1][3] += 0.2f;
		// Update ipd_world to match corrupted eye baseline so we hit dual_eye_mismatch rather than bad_ipd_or_scale
		auto r = tracker.update({.frame_id = 2, .eye_pose = e0, .has_camera_pose = true, .view_matrix = v_bad, .ipd_world = 0.0f});
		CHECK(r.st == spacewarp_app_delta_tracker::status::dual_eye_mismatch or
		      r.st == spacewarp_app_delta_tracker::status::scale_jump);
		CHECK(r.force_discontinuity);
		CHECK(not r.app_delta.has_value());

		// Also test pure rotation mismatch (keeps IPD unchanged)
		spacewarp_app_delta_tracker t2;
		t2.update({.frame_id = 1, .eye_pose = e0, .has_camera_pose = true, .view_matrix = v0, .ipd_world = float(s.ipd_xr)});
		rig_state s_rot = s;
		s_rot.app_rot = from_euler_yxz(10.0, 0.0, 0.0);
		auto v_rot = make_views(s_rot, e0);
		auto v_mix = v0;
		v_mix[1] = v_rot[1];
		auto r2 = t2.update({.frame_id = 2, .eye_pose = e0, .has_camera_pose = true, .view_matrix = v_mix, .ipd_world = 0.0f});
		CHECK(r2.st == spacewarp_app_delta_tracker::status::dual_eye_mismatch);
		CHECK(r2.force_discontinuity);
		CHECK(not r2.app_delta.has_value());
	}

	// Teleport (>2m) and clean recovery on next frame
	{
		spacewarp_app_delta_tracker tracker;
		tracker.update({.frame_id = 1, .eye_pose = e0, .has_camera_pose = true, .view_matrix = v0, .ipd_world = float(s.ipd_xr)});
		rig_state s_tp = s;
		s_tp.app_pos = {5.0, 0.0, 0.0};
		auto v_tp = make_views(s_tp, e0);
		auto r_tp = tracker.update({.frame_id = 2, .eye_pose = e0, .has_camera_pose = true, .view_matrix = v_tp, .ipd_world = float(s.ipd_xr)});
		CHECK(r_tp.st == spacewarp_app_delta_tracker::status::teleport);
		CHECK(r_tp.force_discontinuity);
		CHECK(not r_tp.app_delta.has_value());

		s_tp.app_pos = {5.1, 0.0, 0.0};
		auto v_rec = make_views(s_tp, e0);
		auto r_rec = tracker.update({.frame_id = 3, .eye_pose = e0, .has_camera_pose = true, .view_matrix = v_rec, .ipd_world = float(s.ipd_xr)});
		CHECK(r_rec.st == spacewarp_app_delta_tracker::status::ok);
		CHECK(not r_rec.force_discontinuity);
		CHECK(r_rec.app_delta.has_value());
		CHECK(r_rec.app_delta->prev_frame_idx == 2);
		verify_reprojection(e0, e0, v_tp, v_rec, 1.0, r_rec.app_delta->pose);
	}

	// Rotation teleport (>45 deg)
	{
		spacewarp_app_delta_tracker tracker;
		tracker.update({.frame_id = 1, .eye_pose = e0, .has_camera_pose = true, .view_matrix = v0, .ipd_world = float(s.ipd_xr)});
		rig_state s_tp = s;
		s_tp.app_rot = from_euler_yxz(60.0, 0.0, 0.0);
		auto v_tp = make_views(s_tp, e0);
		auto r_tp = tracker.update({.frame_id = 2, .eye_pose = e0, .has_camera_pose = true, .view_matrix = v_tp, .ipd_world = float(s.ipd_xr)});
		CHECK(r_tp.st == spacewarp_app_delta_tracker::status::teleport);
		CHECK(r_tp.force_discontinuity);
		CHECK(not r_tp.app_delta.has_value());
	}

	// Pose loss after active pose triggers force_discontinuity
	{
		spacewarp_app_delta_tracker tracker;
		tracker.update({.frame_id = 1, .eye_pose = e0, .has_camera_pose = true, .view_matrix = v0, .ipd_world = float(s.ipd_xr)});
		auto r_lost = tracker.update({.frame_id = 2, .eye_pose = e0, .has_camera_pose = false});
		CHECK(r_lost.st == spacewarp_app_delta_tracker::status::no_pose);
		CHECK(r_lost.force_discontinuity);
		CHECK(not r_lost.app_delta.has_value());

		// Second frame still without pose does not keep forcing discontinuity
		auto r_lost2 = tracker.update({.frame_id = 3, .eye_pose = e0, .has_camera_pose = false});
		CHECK(r_lost2.st == spacewarp_app_delta_tracker::status::no_pose);
		CHECK(not r_lost2.force_discontinuity);
	}

	// NaN matrix rejected cleanly
	{
		spacewarp_app_delta_tracker tracker;
		auto v_nan = v0;
		v_nan[0][5] = std::numeric_limits<float>::quiet_NaN();
		auto r = tracker.update({.frame_id = 1, .eye_pose = e0, .has_camera_pose = true, .view_matrix = v_nan});
		CHECK(r.st == spacewarp_app_delta_tracker::status::invalid_matrix);
	}

	std::printf("[PASS] safety gates: oblique_proj, handedness_flip, scale_jump, dual_eye_mismatch, teleport+recovery, no_pose, NaN\n");
}

} // namespace

int main()
{
	test_pure_hmd_unity_lh();
	test_avatar_scaling();
	test_locomotion_turn_and_combined();
	test_safety_gates();
	std::printf("ALL spacewarp_app_delta tests PASSED\n");
	return 0;
}
