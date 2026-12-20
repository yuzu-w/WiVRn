/*
 * WiVRn VR streaming - Stage 4b.2 residual motion unit tests (CPU only)
 *
 * Build & run:
 *   g++ -std=c++23 -O2 -Wall -Wextra -Werror -Wno-missing-field-initializers -Wno-unused-parameter -Wno-sign-compare \
 *     -Icommon -Iserver -Iserver/driver -Iserver/compositor -Ibuild-server/common -isystem external \
 *     tests/test_flow_residual.cpp server/compositor/flow_residual.cpp common/spacewarp_flow_codec.cpp \
 *     common/spacewarp_codec.cpp common/smp.cpp common/crypto.cpp -lz -lcrypto -o /tmp/test_flow_residual
 *   /tmp/test_flow_residual
 *
 * The camera motion reference below is a copy of the headset code (client/scenes/stream_spacewarp.cpp,
 * identity app space delta, and client/shaders/spacewarp_depth.frag.glsl).
 */

#include "flow_residual.h"
#include "spacewarp_flow_codec.h"
#include "spacewarp_sharding.h"
#include "wivrn_serialization.h"

#define GLM_FORCE_DEPTH_ZERO_TO_ONE
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

using namespace wivrn;

static int failures = 0;
#define CHECK(cond)                                                     \
	do                                                                  \
	{                                                                   \
		if (not(cond))                                                  \
		{                                                               \
			std::printf("CHECK FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			++failures;                                                 \
		}                                                               \
	} while (0)

namespace
{
// ---- headset reference ----
glm::dmat4 spacewarp_projection_matrix(const flow_fov & fov, double zn, double zf)
{
	const double l = std::tan(fov.left);
	const double r = std::tan(fov.right);
	const double t = std::tan(fov.up);
	const double b = std::tan(fov.down);
	return glm::dmat4{
	        {2.0 / (r - l), 0.0, 0.0, 0.0},
	        {0.0, 2.0 / (b - t), 0.0, 0.0},
	        {(r + l) / (r - l), (t + b) / (b - t), -zf / (zf - zn), -1.0},
	        {0.0, 0.0, -(zf * zn) / (zf - zn), 0.0},
	};
}

glm::dquat to_dquat(const flow_pose & p)
{
	return glm::normalize(glm::dquat(p.orientation[3], p.orientation[0], p.orientation[1], p.orientation[2]));
}

glm::dvec3 to_dvec3(const flow_pose & p)
{
	return {p.position[0], p.position[1], p.position[2]};
}

// MV (cur_ndc - prev_ndc).xy of the headset shader at uv for depth d
glm::dvec2 reference_mv(const flow_pose & cur, const flow_pose & prev, const flow_fov & cur_fov, const flow_fov & prev_fov, glm::dvec2 uv, double d)
{
	const glm::dquat q_prev_inv = glm::conjugate(to_dquat(prev));
	const glm::dquat q_rel = q_prev_inv * to_dquat(cur);
	const glm::dvec3 t_rel = q_prev_inv * (to_dvec3(cur) - to_dvec3(prev));
	glm::dmat4 prev_view_from_cur_view = glm::mat4_cast(q_rel);
	prev_view_from_cur_view[3] = glm::dvec4(t_rel, 1.0);
	const glm::dmat4 m = spacewarp_projection_matrix(prev_fov, 0.05, 1000) * prev_view_from_cur_view;

	const glm::dvec2 tan_xy(
	        glm::mix(std::tan(cur_fov.left), std::tan(cur_fov.right), uv.x),
	        glm::mix(std::tan(cur_fov.up), std::tan(cur_fov.down), uv.y));
	const glm::dvec4 cur_view_pos(tan_xy * d, -d, 1.0);
	const glm::dvec4 prev_clip = m * cur_view_pos;
	return (uv * 2.0 - 1.0) - glm::dvec2(prev_clip) / prev_clip.w;
}

flow_pose random_pose(std::mt19937 & rng, double angle, double dist)
{
	std::uniform_real_distribution<double> u(-1, 1);
	glm::dvec3 axis = glm::normalize(glm::dvec3(u(rng), u(rng), u(rng)));
	glm::dquat q = glm::angleAxis(angle * u(rng), axis);
	return {
	        .orientation = {q.x, q.y, q.z, q.w},
	        .position = {dist * u(rng), 1.6 + dist * u(rng), dist * u(rng)},
	};
}

flow_pose compose(const flow_pose & a, double yaw, glm::dvec3 move)
{
	glm::dquat q = to_dquat(a) * glm::angleAxis(yaw, glm::dvec3(0, 1, 0));
	glm::dvec3 p = to_dvec3(a) + move;
	return {.orientation = {q.x, q.y, q.z, q.w}, .position = {p.x, p.y, p.z}};
}

void test_camera_motion()
{
	std::mt19937 rng(1);
	const flow_fov fov{-0.95, 0.80, 0.85, -0.90};
	double max_err = 0;
	for (int i = 0; i < 200; ++i)
	{
		const flow_pose prev = random_pose(rng, 1.0, 0.5);
		const flow_pose cur = compose(prev, 0.02 * (i % 7 - 3), {0.003 * (i % 5), -0.002, 0.004});
		std::uniform_real_distribution<double> u(0, 1);
		const glm::dvec2 uv(u(rng), u(rng));
		const double d = 0.1 + 20 * u(rng);
		double mx, my;
		CHECK(flow_camera_motion(cur, prev, fov, fov, uv.x, uv.y, d, mx, my));
		const auto ref = reference_mv(cur, prev, fov, fov, uv, d);
		max_err = std::max({max_err, std::abs(mx - ref.x), std::abs(my - ref.y)});
	}
	std::printf("camera motion vs headset reference: max error %.2e NDC\n", max_err);
	CHECK(max_err < 1e-9);
}

struct scene
{
	uint32_t luma_w = 4128, luma_h = 4324;
	uint32_t gw = (luma_w + 7) / 8, gh = (luma_h + 7) / 8;
	flow_fov fov{-0.95, 0.80, 0.85, -0.90};
	flow_pose prev, cur;
	flow_depth_frame depth;
	std::array<std::vector<int16_t>, 2> flow;
	std::array<std::vector<uint32_t>, 2> proj;
	// moving object: grid cells [ox0, ox1) x [oy0, oy1) on eye 0, extra content motion in pixels
	uint32_t ox0 = 100, ox1 = 160, oy0 = 200, oy1 = 260;
	int extra_x = 20, extra_y = -8;

	scene()
	{
		std::mt19937 rng(7);
		prev = random_pose(rng, 1.0, 0.3);
		cur = compose(prev, 0.015, {0.004, 0.001, -0.003});

		depth.valid = true;
		depth.width = depth.height = 384;
		depth.near_z = {0.01f, 0.01f};
		depth.far_z = {200.f, 200.f};
		depth.format = spacewarp_depth_format::d16_log_depth;
		depth.precision_bits = 12;
		depth.codes.resize(2 * 384 * 384);
		for (uint32_t e = 0; e < 2; ++e)
			for (uint32_t y = 0; y < 384; ++y)
				for (uint32_t x = 0; x < 384; ++x)
					depth.codes[(e * 384 + y) * 384 + x] = uint16_t(1500 + (x * 7 + y * 3) % 2000);

		for (int e = 0; e < 2; ++e)
		{
			flow[e].resize(2 * size_t(gw) * gh);
			proj[e].assign(size_t(gw) * gh, 127u | (0u << 8) | (127u << 16));
		}
	}

	double depth_at(int eye, double u, double v) const
	{
		const uint32_t x = std::min<uint32_t>(uint32_t(u * 384), 383), y = std::min<uint32_t>(uint32_t(v * 384), 383);
		const uint16_t c = depth.codes[(eye * 384 + y) * 384 + x];
		const double raw = spacewarp_expand_to_unorm16(c, 12) / 65535.0;
		const double zn = depth.near_z[eye], zf = depth.far_z[eye];
		return std::clamp(zn * std::exp2(raw * std::log2(zf / zn)), 0.1, zf);
	}

	// FFX-like integer flow from the headset reference camera motion (+ object motion)
	void make_flow(bool with_object)
	{
		for (int e = 0; e < 2; ++e)
			for (uint32_t y = 0; y < gh; ++y)
				for (uint32_t x = 0; x < gw; ++x)
				{
					const glm::dvec2 uv(std::min((x * 8.0 + 4) / luma_w, 1.0), std::min((y * 8.0 + 4) / luma_h, 1.0));
					const auto mv = reference_mv(cur, prev, fov, fov, uv, depth_at(e, uv.x, uv.y));
					double px = mv.x * luma_w / 2, py = mv.y * luma_h / 2; // content motion in pixels
					if (with_object and e == 0 and x >= ox0 and x < ox1 and y >= oy0 and y < oy1)
					{
						px += extra_x;
						py += extra_y;
					}
					int16_t * f = flow[e].data() + 2 * (size_t(y) * gw + x);
					f[0] = int16_t(std::lround(-px));
					f[1] = int16_t(std::lround(-py));
				}
	}

	flow_residual_input input() const
	{
		return {
		        .luma_width = luma_w,
		        .luma_height = luma_h,
		        .grid_width = gw,
		        .grid_height = gh,
		        .flow = {flow[0].data(), flow[1].data()},
		        .projection = {proj[0].data(), proj[1].data()},
		        .cur_pose = {cur, cur},
		        .prev_pose = {prev, prev},
		        .cur_fov = {fov, fov},
		        .prev_fov = {fov, fov},
		        .depth = &depth,
		};
	}
};

void test_residual()
{
	scene sc;
	flow_residual_params params;
	std::vector<int8_t> out;
	flow_residual_stats st;

	// Camera motion only: everything cancels (integer flow rounding is below the dead zone)
	sc.make_flow(false);
	CHECK(compute_flow_residual(sc.input(), params, out, st));
	std::printf("camera only: nonzero %zu / %zu, rejected %zu\n", st.nonzero, st.cells, st.rejected);
	CHECK(st.nonzero == 0);
	CHECK(st.rejected == 0);

	// Moving object on eye 0
	sc.make_flow(true);
	const auto t0 = std::chrono::steady_clock::now();
	CHECK(compute_flow_residual(sc.input(), params, out, st));
	const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
	size_t inside = 0, exact = 0, outside = 0;
	const int ex = int(std::lround(sc.extra_x / params.step_px)), ey = int(std::lround(sc.extra_y / params.step_px));
	for (int e = 0; e < 2; ++e)
		for (uint32_t y = 0; y < sc.gh; ++y)
			for (uint32_t x = 0; x < sc.gw; ++x)
			{
				const int8_t * q = out.data() + 2 * ((size_t(e) * sc.gh + y) * sc.gw + x);
				const bool in_obj = e == 0 and x >= sc.ox0 and x < sc.ox1 and y >= sc.oy0 and y < sc.oy1;
				if (in_obj)
				{
					++inside;
					exact += std::abs(q[0] - ex) <= 1 and std::abs(q[1] - ey) <= 1;
				}
				else
					outside += q[0] or q[1];
			}
	std::printf("object: %zu/%zu cells within 1 step of (%d, %d), %zu non zero outside, cpu %.2f ms (%ux%u x2)\n",
	            exact, inside, ex, ey, outside, ms, sc.gw, sc.gh);
	CHECK(exact == inside);
	CHECK(outside == 0);

	// A huge view space quad in front of everything: no residual anywhere
	{
		const flow_overlay wall{.type = flow_overlay::kind::quad, .view_space = true, .pose = {.position = {0, 0, -1}}, .width = 100, .height = 100};
		auto in = sc.input();
		in.overlays = {&wall, 1};
		flow_residual_stats ost;
		CHECK(compute_flow_residual(in, params, out, ost));
		CHECK(ost.nonzero == 0);
		CHECK(ost.overlay == size_t(2) * sc.gw * sc.gh);
		std::printf("overlay: %zu cells cleared, %zu non zero\n", ost.overlay, ost.nonzero);
	}
	// Cost with a WayVR like set of panels: 4 quads and 2 cylinders around the user
	{
		std::vector<flow_overlay> panels;
		for (int i = 0; i < 4; ++i)
			panels.push_back({.type = flow_overlay::kind::quad, .pose = {.orientation = {0, std::sin(0.2 * i), 0, std::cos(0.2 * i)}, .position = {0.4 * i - 0.6, 0.2 * i, -1.2}}, .width = 0.6, .height = 0.4});
		panels.push_back({.type = flow_overlay::kind::cylinder, .pose = {.position = {0, 0, 0}}, .radius = 1.5, .central_angle = 1.2, .aspect_ratio = 2});
		panels.push_back({.type = flow_overlay::kind::cylinder, .view_space = true, .pose = {.position = {0, -0.3, 0}}, .radius = 0.8, .central_angle = 0.6, .aspect_ratio = 3});
		auto in = sc.input();
		in.overlays = panels;
		flow_residual_stats ost;
		const auto t1 = std::chrono::steady_clock::now();
		CHECK(compute_flow_residual(in, params, out, ost));
		const double oms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count();
		std::printf("6 panels: %.1f%% of the cells covered, cpu %.2f ms (no panels %.2f ms)\n", 100.0 * ost.overlay / ost.cells, oms, ms);
		CHECK(ost.overlay > 0);
		CHECK(oms < ms + 2.0);
	}

	// Projection: an edge with a vertical normal keeps only the y component
	for (uint32_t y = sc.oy0; y < sc.oy1; ++y)
		for (uint32_t x = sc.ox0; x < sc.ox1; ++x)
			sc.proj[0][size_t(y) * sc.gw + x] = 0u | (0u << 8) | (127u << 16);
	CHECK(compute_flow_residual(sc.input(), params, out, st));
	{
		const int8_t * q = out.data() + 2 * (size_t(sc.oy0 + 10) * sc.gw + sc.ox0 + 10);
		std::printf("edge projection: q = (%d, %d)\n", q[0], q[1]);
		CHECK(q[0] == 0 and std::abs(q[1] - ey) <= 1);
	}

	// Flat: zero projection removes the residual
	for (auto & p: sc.proj[0])
		p = 0;
	CHECK(compute_flow_residual(sc.input(), params, out, st));
	CHECK(st.nonzero == 0);

	// Isolated cell
	for (auto & p: sc.proj[0])
		p = 127u | (127u << 16);
	sc.ox1 = sc.ox0 + 1;
	sc.oy1 = sc.oy0 + 1;
	sc.make_flow(true);
	CHECK(compute_flow_residual(sc.input(), params, out, st));
	CHECK(st.nonzero == 0 and st.isolated == 1);

	// No depth
	flow_residual_input in = sc.input();
	in.depth = nullptr;
	CHECK(not compute_flow_residual(in, params, out, st));
}

void test_codec_and_shards()
{
	scene sc;
	sc.make_flow(true);
	flow_residual_params params;
	std::vector<int8_t> raw;
	flow_residual_stats st;
	CHECK(compute_flow_residual(sc.input(), params, raw, st));

	spacewarp_flow_codec codec;
	std::vector<uint8_t> compressed;
	const auto t0 = std::chrono::steady_clock::now();
	CHECK(codec.encode(raw, spacewarp_flow_compression::deflate, compressed));
	const double enc_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
	std::vector<int8_t> decoded;
	const auto t1 = std::chrono::steady_clock::now();
	CHECK(codec.decode(compressed, spacewarp_flow_compression::deflate, raw.size(), decoded));
	const double dec_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count();
	CHECK(decoded == raw);
	std::printf("codec: %zu -> %zu bytes (%zu non zero cells), encode %.2f ms, decode %.2f ms\n",
	            raw.size(), compressed.size(), st.nonzero, enc_ms, dec_ms);
	CHECK(not codec.decode(compressed, spacewarp_flow_compression::deflate, raw.size() + 1, decoded));
	{
		std::vector<uint8_t> delta;
		CHECK(codec.encode(raw, spacewarp_flow_compression::delta_deflate, delta));
		std::vector<int8_t> back;
		CHECK(codec.decode(delta, spacewarp_flow_compression::delta_deflate, raw.size(), back));
		CHECK(back == raw);
		std::printf("delta codec: %zu bytes (plain deflate %zu)\n", delta.size(), compressed.size());
		// Noisy residual (worst case for the delta)
		std::mt19937 rng(3);
		std::vector<int8_t> noisy(raw.size());
		for (size_t i = 0; i < noisy.size(); ++i)
			noisy[i] = (i / 2000) % 3 == 0 ? int8_t(int(rng() % 9) - 4) : 0;
		CHECK(codec.encode(noisy, spacewarp_flow_compression::delta_deflate, delta));
		CHECK(codec.decode(delta, spacewarp_flow_compression::delta_deflate, noisy.size(), back));
		CHECK(back == noisy);
	}
	std::vector<uint8_t> truncated(compressed.begin(), compressed.begin() + compressed.size() / 2);
	CHECK(not codec.decode(truncated, spacewarp_flow_compression::deflate, raw.size(), decoded));

	// Sharding + serialization round trip
	encoded_flow_frame f{
	        .frame_idx = 1234,
	        .header = {
	                .prev_frame_idx = 1233,
	                .width = uint16_t(sc.gw),
	                .height = uint16_t(sc.gh),
	                .luma_width = uint16_t(sc.luma_w),
	                .luma_height = uint16_t(sc.luma_h),
	                .ndc_step = {float(2 * params.step_px / sc.luma_w), float(2 * params.step_px / sc.luma_h)},
	                .uncompressed_size = uint32_t(raw.size()),
	                .compression = spacewarp_flow_compression::deflate,
	                .flags = 0,
	        },
	        .compressed_payload = compressed,
	};
	std::vector<uint8_t> reassembled;
	size_t count = 0;
	bool header_ok = false;
	const size_t n = spacewarp_emit_flow_shards(f, to_headset::spacewarp_flow_shard::max_payload_size, [&](to_headset::spacewarp_flow_shard && shard) {
		serialization_packet p;
		p.serialize(shard);
		std::vector<uint8_t> bytes;
		for (const auto & span: static_cast<std::vector<std::span<uint8_t>> &>(p))
			bytes.insert(bytes.end(), span.begin(), span.end());
		std::shared_ptr<uint8_t[]> memory(new uint8_t[bytes.size()]);
		std::memcpy(memory.get(), bytes.data(), bytes.size());
		deserialization_packet d(memory, std::span<uint8_t>(memory.get(), bytes.size()));
		auto s = d.deserialize<to_headset::spacewarp_flow_shard>();
		CHECK(d.empty());
		CHECK(s.frame_idx == 1234 and s.shard_idx == count);
		if (s.shard_idx == 0)
			header_ok = s.header and s.header->prev_frame_idx == 1233 and s.header->width == sc.gw and s.header->uncompressed_size == raw.size();
		else
			CHECK(not s.header);
		reassembled.insert(reassembled.end(), s.payload.begin(), s.payload.end());
		++count;
	});
	CHECK(n == count and n > 0);
	CHECK(header_ok);
	CHECK(reassembled == compressed);
	std::printf("shards: %zu\n", n);

	std::vector<uint8_t> big(to_headset::spacewarp_flow_shard::max_payload_size * to_headset::spacewarp_flow_shard::max_shards + 1);
	f.compressed_payload = big;
	CHECK(spacewarp_emit_flow_shards(f, to_headset::spacewarp_flow_shard::max_payload_size, [](auto &&) {}) == 0);
}

void test_depth_cache()
{
	flow_depth_cache cache;
	auto make = [](uint64_t i) {
		auto f = std::make_shared<flow_depth_frame>();
		f->frame_idx = i;
		return f;
	};
	cache.push(make(10));
	CHECK(cache.wait(10, std::chrono::milliseconds(0)));
	// Newer frame present: no wait
	const auto t0 = std::chrono::steady_clock::now();
	cache.push(make(12));
	CHECK(not cache.wait(11, std::chrono::milliseconds(500)));
	CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(100));
	// Not there yet: times out
	CHECK(not cache.wait(13, std::chrono::milliseconds(5)));
	for (uint64_t i = 13; i < 30; ++i)
		cache.push(make(i));
	CHECK(not cache.wait(12, std::chrono::milliseconds(0)));
	CHECK(cache.wait(29, std::chrono::milliseconds(0)));
}
} // namespace

void test_overlay_mask()
{
	// 45 degree fov each side, grid 100x100 over 800x800 luma
	const flow_fov fov{.left = -M_PI / 4, .right = M_PI / 4, .up = M_PI / 4, .down = -M_PI / 4};
	flow_pose eye{};
	eye.position = {0.3, 1.5, 0};
	std::vector<uint8_t> mask;

	// 1 m x 1 m quad 1 m in front: covers |tan| <= 0.5, i.e. the central half of the grid
	flow_overlay quad{.type = flow_overlay::kind::quad, .pose = {.position = {0.3, 1.5, -1}}, .width = 1, .height = 1};
	size_t n = flow_overlay_mask({&quad, 1}, 0, eye, fov, 800, 800, 100, 100, mask);
	CHECK(n > 2300 and n < 2700);
	CHECK(mask[50 * 100 + 50] == 1 and mask[5 * 100 + 5] == 0 and mask[50 * 100 + 90] == 0);
	// Behind the eye: nothing
	quad.pose.position[2] = 1;
	CHECK(flow_overlay_mask({&quad, 1}, 0, eye, fov, 800, 800, 100, 100, mask) == 0);
	// Not visible to this eye
	quad.pose.position[2] = -1;
	quad.eyes = 2;
	CHECK(flow_overlay_mask({&quad, 1}, 0, eye, fov, 800, 800, 100, 100, mask) == 0);
	// Eye turned 90 degrees left (looking at -x): the quad at -z is out of view
	quad.eyes = 3;
	flow_pose turned = eye;
	turned.orientation = {0, std::sin(M_PI / 4), 0, std::cos(M_PI / 4)};
	CHECK(flow_overlay_mask({&quad, 1}, 0, turned, fov, 800, 800, 100, 100, mask) == 0);
	// View space quad stays in view
	quad.view_space = true;
	quad.pose.position = {0, 0, -1};
	CHECK(flow_overlay_mask({&quad, 1}, 0, turned, fov, 800, 800, 100, 100, mask) > 2300);

	// Cylinder seen from its center: radius 2, 90 degree arc, aspect 1 -> height = pi/2 * 2 = 3.14,
	// half height 1.57 at distance 2 -> tan 0.785; horizontal +-45 degrees: full width,
	// rows with |tan| <= 0.785 / cos(azimuth)
	flow_overlay cyl{.type = flow_overlay::kind::cylinder, .pose = {.position = {0.3, 1.5, 0}}, .radius = 2, .central_angle = M_PI / 2, .aspect_ratio = 1};
	n = flow_overlay_mask({&cyl, 1}, 0, eye, fov, 800, 800, 100, 100, mask);
	CHECK(mask[50 * 100 + 1] == 1 and mask[50 * 100 + 98] == 1 and mask[1 * 100 + 50] == 0);
	CHECK(n > 7000 and n < 9900);
	std::printf("overlay mask: quad and cylinder ok (cylinder %zu cells)\n", n);

	// Residual cleared under the overlay
	// (compute_flow_residual integration checked in test_residual)
}

int main()
{
	test_overlay_mask();
	test_camera_motion();
	test_residual();
	test_codec_and_shards();
	test_depth_cache();
	std::printf("%s (%d failures)\n", failures ? "FAIL" : "PASS", failures);
	return failures ? 1 : 0;
}
